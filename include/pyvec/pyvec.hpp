// SPDX-License-Identifier: MIT

/// @file pyvec/pyvec.hpp
/// @brief Contiguous-until-shared C++20 sequence with stable owning handles.
///
/// `pyvec::PyVec<T>` behaves like a mutable sequence for language bindings that
/// expose persistent references to elements:
///
/// - **Storage promotion.** A sequence starts in contiguous `std::vector<T>`
///   storage (including O(1) transfer via `PyVec<T>(std::vector<T>&&)`). It
///   promotes lazily to paged storage (`PagedValues`) when owning handles are
///   taken or written. Flat storage has no handles, so value-only edits
///   (insert, erase, reorder) keep it flat. Paged storage moves to indirect
///   slot storage (`IndirectOrder`) when slots are reordered or erased, or
///   inserted before the end. Operations never demote storage on their own;
///   `try_flatten()` returns to flat storage once no handle outside the
///   sequence remains, and deep copies produce a fresh flat sequence.
/// - **Handles vs. borrows.** Owning handles (`std::shared_ptr<T>`) returned by
///   `at_shared()`, `pop_shared()`, `handles()`, and `make_handle<T>()` remain
///   valid across reordering, erasure, and container destruction, and may be
///   released from another thread. References, pointers (`flat_data()`,
///   `flat_span()`), and iterators borrow until the next structural mutation or
///   storage promotion.
/// - **Page batching vs. prompt destruction.** Trivially destructible types
///   with `sizeof(T) <= 64` share 4 KiB pages; a live handle keeps its page
///   allocated until the last handle on that page exits. Larger or
///   non-trivially destructible types have independent owners, so erasing a
///   slot destroys `T` as soon as its last handle is released.
/// - **Exception safety.** Structural promotions and multi-element edits stage
///   allocations and potentially throwing copies before committing; invalid
///   indices, slices, null handles, or throwing callbacks leave storage and
///   values unchanged.
/// - **Thread safety.** Concurrent mutation of a sequence, or concurrent access
///   to a shared mutable element across threads, requires external
///   synchronization. Releasing owning handles from another thread is safe.

#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <compare>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <ranges>
#include <span>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace pyvec {
namespace detail {

// Thread-local 4 KiB slab for small trivially destructible pinned values.
// Handles alias this page's shared_ptr, so the page stays alive until every
// handle constructed from it has been released on any thread.
template<typename T>
struct PinPage {
    struct Slot {
        alignas(T) std::byte bytes[sizeof(T)];
    };

    std::array<Slot, 4096 / sizeof(T)> slots;
    std::size_t                        used = 0;

    // Returns the active thread-local page pointer, or nullptr once this
    // thread's cache has been destroyed during thread teardown.
    [[nodiscard]] static std::shared_ptr<PinPage>* current() noexcept {
        static constinit thread_local bool retired = false;
        struct Cache {
            std::shared_ptr<PinPage> page;
            ~Cache() { retired = true; }
        };
        if (retired) { return nullptr; }
        static thread_local Cache cache;
        return &cache.page;
    }
};

}   // namespace detail

/// Constructs a stable, mutable object of type `T` with shared ownership.
///
/// Trivially destructible, non-cv-qualified types with `sizeof(T) <= 64` are
/// packed into a thread-local 4 KiB page and returned via an aliasing
/// `std::shared_ptr<T>`. Handles may outlive their creating thread and be
/// released on any thread; the backing page is freed once every handle on that
/// page exits.
///
/// Larger types, non-trivially destructible types, cv-qualified types, and
/// calls made during thread-local teardown fall back to `std::make_shared<T>`
/// so each object has an independent control block and is destroyed promptly
/// when its last handle is released.
///
/// Allocation and constructor exceptions propagate to the caller without
/// corrupting the active page, including when `T`'s constructor re-entrantly
/// calls `make_handle<T>`.
///
/// @code
/// auto a = pyvec::make_handle<int>(42);
/// auto b = pyvec::make_handle<int>(7);
/// *a = 99;
/// @endcode
template<typename T, typename... Args>
[[nodiscard]] std::shared_ptr<T> make_handle(Args&&... args) {
    if constexpr (
        std::is_trivially_destructible_v<T> && sizeof(T) <= 64
        && !std::is_const_v<T> && !std::is_volatile_v<T>
    ) {
        auto* current = detail::PinPage<T>::current();
        if (current == nullptr) {
            // Destructors of earlier thread_local objects can call make_handle
            // after PinPage's cache has already been torn down.
            return std::make_shared<T>(std::forward<Args>(args)...);
        }
        if (!*current || (*current)->used == (*current)->slots.size()) {
            *current = std::make_shared_for_overwrite<detail::PinPage<T>>();
        }
        auto page = *current;
        // Reserve the slot before invoking T's constructor: T may re-entrantly
        // call make_handle<T>, and a throwing constructor leaves an unused
        // trivially destructible slot harmlessly skipped.
        auto& slot = page->slots[page->used++];
        auto* value
            = std::construct_at(reinterpret_cast<T*>(slot.bytes), std::forward<Args>(args)...);
        return std::shared_ptr<T>(std::move(page), value);
    } else {
        return std::make_shared<T>(std::forward<Args>(args)...);
    }
}

namespace detail {

// Direct paged storage for sequences that need stable element addresses without
// slot indirection.
//
// Small trivially destructible values live inline in each page and alias the
// page's shared_ptr. All other values live in individual Cell allocations so
// erasing a slot destroys T as soon as its last handle exits, even while a
// neighboring slot on the same page remains pinned.
template<typename T>
class PagedValues {
public:
    using Handle = std::shared_ptr<T>;
    // Power-of-two slot count capped at 256, keeping inline pages within 4 KiB.
    static constexpr std::size_t page_size
        = sizeof(T) <= 64 ? std::bit_floor(std::min<std::size_t>(256, 4096 / sizeof(T))) : 256;
    static constexpr bool is_inline = std::is_trivially_destructible_v<T> && sizeof(T) <= 64;
    // Uses std::array<T, page_size> for contiguous T spans and memcpy/memmove bulk copies.
    static constexpr bool is_direct_array = is_inline && std::is_nothrow_default_constructible_v<T>
                                            && std::is_trivially_copyable_v<T>;

private:
    // Tracks whether T has been constructed so make_shared_for_overwrite can
    // pre-allocate storage during two-phase promotion and destroy only live T.
    struct Cell {
        alignas(T) std::byte bytes[sizeof(T)];
        bool engaged = false;

        [[nodiscard]] T* address() noexcept { return reinterpret_cast<T*>(bytes); }
        [[nodiscard]] T* value() noexcept { return std::launder(address()); }

        ~Cell() noexcept {
            if (engaged) { std::destroy_at(value()); }
        }
    };

    struct InlineSlot {
        alignas(T) std::byte bytes[sizeof(T)];
    };
    using Slot = std::conditional_t<
        is_direct_array,
        T,
        std::conditional_t<is_inline, InlineSlot, std::shared_ptr<Cell>>>;
    using Page = std::array<Slot, page_size>;

    std::vector<std::shared_ptr<Page>> pages_;
    std::size_t                        size_   = 0;
    bool                               sealed_ = false;

    template<typename F>
    void for_each_page(F&& f) const {
        auto remaining = size_;
        for (const auto& page : pages_) {
            if (remaining == 0) { break; }
            const auto chunk = std::min(page_size, remaining);
            f(*page, chunk);
            remaining -= chunk;
        }
    }

    template<typename Self, typename F>
    static void for_each_impl(Self& self, F& f) {
        using Element = std::conditional_t<std::is_const_v<Self>, const T, T>;
        self.for_each_page([&](Page& page, std::size_t chunk) {
            if constexpr (is_direct_array) {
                for (Element& value : std::span(page.data(), chunk)) { f(value); }
            } else {
                for (std::size_t j = 0; j < chunk; ++j) {
                    auto& entry = page[j];
                    if constexpr (is_inline) {
                        f(*std::launder(reinterpret_cast<Element*>(entry.bytes)));
                    } else {
                        f(static_cast<Element&>(*entry->value()));
                    }
                }
            }
        });
    }

    [[nodiscard]] Slot& slot(std::size_t i) noexcept {
        return (*pages_[i / page_size])[i & (page_size - 1)];
    }

    [[nodiscard]] const Slot& slot(std::size_t i) const noexcept {
        return (*pages_[i / page_size])[i & (page_size - 1)];
    }

    [[nodiscard]] T* address(std::size_t i) noexcept {
        if constexpr (is_direct_array) {
            return std::addressof(slot(i));
        } else if constexpr (is_inline) {
            return reinterpret_cast<T*>(slot(i).bytes);
        } else {
            return slot(i)->address();
        }
    }

public:
    [[nodiscard]] std::size_t size() const noexcept { return size_; }
    [[nodiscard]] bool        can_append() const noexcept { return !sealed_; }

    template<typename F>
    void for_each(F& f) const {
        for_each_impl(*this, f);
    }

    template<typename F>
    void for_each(F& f) {
        for_each_impl(*this, f);
    }

    template<typename F>
    void for_each_segment(F&& f) const
        requires is_direct_array
    {
        for_each_page([&](const Page& page, std::size_t chunk) {
            f(std::span<const T>(page.data(), chunk));
        });
    }

    void copy_to(std::span<T> dst) const {
        std::size_t out = 0;
        if constexpr (is_direct_array) {
            for_each_segment([&](std::span<const T> run) {
                std::memmove(static_cast<void*>(dst.data() + out), run.data(), run.size_bytes());
                out += run.size();
            });
        } else {
            auto assign = [&](const T& value) { dst[out++] = value; };
            for_each(assign);
        }
    }

    void append_to(std::vector<T>& out) const
        requires is_direct_array
    {
        for_each_segment([&](std::span<const T> run) {
            out.insert(out.end(), run.data(), run.data() + run.size());
        });
    }

    template<typename Check>
    [[nodiscard]] bool all_owners(Check& check) const {
        for (const auto& page : pages_) {
            if (!page) { continue; }
            if (!check(page)) { return false; }
            if constexpr (!is_inline) {
                for (const auto& cell : *page) {
                    if (cell && !check(cell)) { return false; }
                }
            }
        }
        return true;
    }

    void reserve(std::size_t capacity) {
        pages_.reserve(capacity / page_size + ((capacity & (page_size - 1)) != 0));
    }

    template<typename... Args>
    T& emplace_back(Args&&... args) {
        const auto page = size_ / page_size;
        if (page == pages_.size()) [[unlikely]] {
            pages_.push_back(std::make_shared_for_overwrite<Page>());
        }
        auto& entry = (*pages_[page])[size_ & (page_size - 1)];
        if constexpr (is_direct_array) {
            auto* place = std::addressof(entry);
            if constexpr (std::is_nothrow_constructible_v<T, Args...>) {
                std::construct_at(place, std::forward<Args>(args)...);
            } else {
                try {
                    std::construct_at(place, std::forward<Args>(args)...);
                } catch (...) {
                    std::construct_at(place);
                    throw;
                }
            }
            ++size_;
            return *place;
        } else if constexpr (is_inline) {
            auto* object
                = std::construct_at(reinterpret_cast<T*>(entry.bytes), std::forward<Args>(args)...);
            ++size_;
            return *object;
        } else {
            auto  cell    = std::make_shared_for_overwrite<Cell>();
            auto* object  = std::construct_at(cell->address(), std::forward<Args>(args)...);
            cell->engaged = true;
            entry         = std::move(cell);
            ++size_;
            return *object;
        }
    }

    // Phase 1 of flat-to-paged promotion: performs every allocation and any
    // potentially throwing copy without mutating the source span. Move-only
    // types leave slots unconstructed until finish() runs at commit time.
    void prepare(std::span<T> values) {
        const auto n = values.size();
        reserve(n);
        for (std::size_t base = 0; base < n; base += page_size) {
            const auto chunk = std::min(page_size, n - base);
            auto       page  = std::make_shared_for_overwrite<Page>();
            if constexpr (is_direct_array) {
                if constexpr (std::is_copy_constructible_v<T>) {
                    std::memcpy(
                        static_cast<void*>(page->data()), values.data() + base, chunk * sizeof(T)
                    );
                }
            } else {
                for (std::size_t j = 0; j < chunk; ++j) {
                    if constexpr (!is_inline) {
                        (*page)[j] = std::make_shared_for_overwrite<Cell>();
                    }
                    if constexpr (std::is_copy_constructible_v<T>) {
                        if constexpr (is_inline) {
                            std::construct_at(
                                reinterpret_cast<T*>((*page)[j].bytes),
                                std::as_const(values[base + j])
                            );
                        } else {
                            std::construct_at(
                                (*page)[j]->address(), std::as_const(values[base + j])
                            );
                            (*page)[j]->engaged = true;
                        }
                    }
                }
            }
            pages_.push_back(std::move(page));
        }
        size_ = n;
    }

    // Phase 2 of flat-to-paged promotion: relocates move-only values without
    // throwing. Must complete before any value() or handle() call.
    void finish(std::span<T> values) noexcept {
        if constexpr (!std::is_copy_constructible_v<T>) {
            static_assert(std::is_nothrow_move_constructible_v<T>);
            for (std::size_t i = 0; i < size_; ++i) {
                std::construct_at(address(i), std::move(values[i]));
                if constexpr (!is_inline) { slot(i)->engaged = true; }
            }
        }
    }

    // Page-aligned contiguous slice for inline types: shares backing pages in
    // O(count / page_size) and seals any partially filled shared tail page so
    // neither sequence can overwrite the other's slots via emplace_back.
    [[nodiscard]] PagedValues slice_aligned(std::size_t start, std::size_t count)
        requires is_inline
    {
        PagedValues result;
        const auto  first_page = start / page_size;
        const auto  last_page  = (start + count - 1) / page_size;
        result.pages_.assign(
            pages_.begin() + static_cast<std::ptrdiff_t>(first_page),
            pages_.begin() + static_cast<std::ptrdiff_t>(last_page + 1)
        );
        result.size_   = count;
        result.sealed_ = (count & (page_size - 1)) != 0;
        if (last_page + 1 == pages_.size() && (size_ & (page_size - 1)) != 0) { sealed_ = true; }
        return result;
    }

    [[nodiscard]] T& value(std::size_t i) noexcept {
        if constexpr (is_direct_array) {
            return slot(i);
        } else {
            return *std::launder(address(i));
        }
    }

    [[nodiscard]] const T& value(std::size_t i) const noexcept {
        const auto& entry = slot(i);
        if constexpr (is_direct_array) {
            return entry;
        } else if constexpr (is_inline) {
            return *std::launder(reinterpret_cast<const T*>(entry.bytes));
        } else {
            return *entry->value();
        }
    }

    [[nodiscard]] bool value_is_shared(std::size_t i) const noexcept {
        if constexpr (is_inline) {
            return pages_[i / page_size].use_count() > 1;
        } else {
            return slot(i).use_count() > 1;
        }
    }

    [[nodiscard]] Handle handle(std::size_t i) noexcept {
        if constexpr (is_inline) {
            return Handle(pages_[i / page_size], std::addressof(value(i)));
        } else {
            auto& cell = slot(i);
            return Handle(cell, cell->value());
        }
    }

    [[nodiscard]] Handle extract(std::size_t i) noexcept {
        if constexpr (is_inline) {
            return handle(i);
        } else {
            auto  cell = std::move(slot(i));
            auto* ptr  = cell->value();
            return Handle(std::move(cell), ptr);
        }
    }

    void release(std::size_t i) noexcept {
        if constexpr (!is_inline) { slot(i).reset(); }
    }

    void release_page(std::size_t page) noexcept { pages_[page].reset(); }
};

// Indirect slot table mapping each logical position to a one-word tagged Id:
//
// - Even Id (`(slot << 1) | 0`): addresses a slot in the migrated PagedValues.
//   `page_counts_` tracks how many logical slots still reference each page; the
//   page is released as soon as its count reaches zero.
// - Odd Id (`(slot << 1) | 1`): indexes `owners_`, the sequence-owned handle
//   table for inserted or externally shared elements. Erased table entries
//   store the next free index (`free_head_`), so `release()` never allocates
//   and `add_owner()` is noexcept after `reserve_owners()`.
template<typename T>
class IndirectOrder {
public:
    using Handle = std::shared_ptr<T>;
    using Id     = std::size_t;
    using Pages  = PagedValues<T>;

private:
    static constexpr auto no_entry = std::numeric_limits<std::size_t>::max();
    using Owner                    = std::variant<Handle, std::size_t>;

    std::vector<Id>          order_;
    Pages                    pages_;
    std::vector<std::size_t> page_counts_;
    std::vector<Owner>       owners_;
    std::size_t              free_head_  = no_entry;
    std::size_t              free_count_ = 0;

    [[nodiscard]] static bool external(Id id) noexcept { return (id & 1U) != 0; }
    [[nodiscard]] static auto index(Id id) noexcept { return id >> 1; }

    [[nodiscard]] static std::size_t page_run(const Id* ids, Id id, std::size_t limit) noexcept {
        if (limit == 1 || ids[1] != id + 2) { return 1; }
        if (limit >= 16) {
            Id   diff     = 0;
            auto expected = id + 4;
            for (std::size_t k = 2; k < limit; ++k, expected += 2) { diff |= ids[k] ^ expected; }
            if (diff == 0) { return limit; }
        }
        std::size_t run = 2;
        while (run < limit && ids[run] == id + 2 * run) { ++run; }
        return run;
    }

public:
    void init_page_counts(std::size_t count, bool zero = false) {
        if (count == 0) { return; }
        const auto total_pages = (count + Pages::page_size - 1) / Pages::page_size;
        page_counts_.assign(total_pages, zero ? 0 : Pages::page_size);
        if (!zero) {
            if (const auto tail = count & (Pages::page_size - 1); tail != 0) {
                page_counts_.back() = tail;
            }
        }
    }

    void prepare_pages(std::size_t count, std::size_t capacity) {
        reserve(capacity);
        init_page_counts(count);
        order_.resize(count);
        for (std::size_t i = 0; i < count; ++i) { order_[i] = i << 1; }
    }

    void prepare_pages_unfilled(std::size_t count, std::size_t capacity, bool zero_counts = false) {
        reserve(capacity);
        init_page_counts(count, zero_counts);
    }

    void adopt_pages(Pages&& pages) noexcept { pages_ = std::move(pages); }
    [[nodiscard]] std::vector<Id>&          order() noexcept { return order_; }
    [[nodiscard]] const std::vector<Id>&    order() const noexcept { return order_; }
    [[nodiscard]] Pages&                    pages() noexcept { return pages_; }
    [[nodiscard]] std::vector<std::size_t>& page_counts() noexcept { return page_counts_; }

    template<typename F>
    void for_each_segment(F&& f) const
        requires Pages::is_direct_array
    {
        const auto n = order_.size();
        for (std::size_t i = 0; i < n;) {
            const auto id = order_[i];
            if (external(id)) {
                f(std::span<const T>(std::addressof(value(id)), 1));
                ++i;
                continue;
            }
            const auto idx   = index(id);
            const auto limit = std::min(Pages::page_size - idx % Pages::page_size, n - i);
            const auto run   = page_run(order_.data() + i, id, limit);
            f(std::span<const T>(std::addressof(pages_.value(idx)), run));
            i += run;
        }
    }

    void copy_to(std::span<T> dst) const {
        std::size_t i = 0;
        if constexpr (Pages::is_direct_array) {
            for_each_segment([&](std::span<const T> run) {
                std::memmove(static_cast<void*>(dst.data() + i), run.data(), run.size_bytes());
                i += run.size();
            });
        } else {
            for (const auto id : order_) { dst[i++] = value(id); }
        }
    }

    void append_to(std::vector<T>& out) const
        requires Pages::is_direct_array
    {
        for_each_segment([&](std::span<const T> run) {
            out.insert(out.end(), run.data(), run.data() + run.size());
        });
    }

    template<typename Check>
    [[nodiscard]] bool all_owners(Check& check) const {
        if (!pages_.all_owners(check)) { return false; }
        for (const auto& owner : owners_) {
            if (const auto* handle = std::get_if<Handle>(&owner); handle && !check(*handle)) {
                return false;
            }
        }
        return true;
    }

    [[nodiscard]] bool has_distinct_values() const {
        if (owners_.size() == free_count_) { return true; }
        const auto shared_handle = [](const Owner& owner) -> const Handle* {
            const auto* handle = std::get_if<Handle>(&owner);
            return handle && handle->use_count() > 1 ? handle : nullptr;
        };
        const auto count = std::ranges::count_if(owners_, shared_handle);
        if (count == 0) { return true; }
        std::vector<const T*> owned;
        owned.reserve(static_cast<std::size_t>(count));
        for (const auto& owner : owners_) {
            if (const auto* handle = shared_handle(owner)) { owned.push_back(handle->get()); }
        }
        std::ranges::sort(owned, std::less<>{});
        if (std::ranges::adjacent_find(owned) != owned.end()) { return false; }
        const auto unshared = [](const auto& owner) { return owner.use_count() == 1; };
        if (pages_.all_owners(unshared)) { return true; }
        return std::ranges::none_of(order_, [&](Id id) {
            return !external(id) && pages_.value_is_shared(index(id))
                   && std::ranges::binary_search(
                       owned, std::addressof(pages_.value(index(id))), std::less<>{}
                   );
        });
    }

    void reserve(std::size_t capacity) { order_.reserve(capacity); }
    void grow(std::size_t capacity) {
        if (capacity <= order_.capacity()) { return; }
        const auto growth = std::min(order_.max_size() - order_.capacity(), order_.capacity() / 2);
        reserve(std::max(capacity, order_.capacity() + growth));
    }
    void reserve_owners(std::size_t count) {
        const auto additional = count > free_count_ ? count - free_count_ : 0;
        // One bit is reserved for the even/odd tag, so owners_ fits at most no_entry / 2 entries.
        constexpr auto max_owners = no_entry / 2;
        if (additional > max_owners - owners_.size()) {
            throw std::overflow_error("too many shared elements");
        }
        if (const auto required = owners_.size() + additional; required > owners_.capacity()) {
            const auto growth = std::min(max_owners - owners_.capacity(), owners_.capacity() / 2);
            owners_.reserve(std::max(required, owners_.capacity() + growth));
        }
    }

    // Caller must have reserved space via reserve_owners() so emplace_back cannot throw.
    [[nodiscard]] Id add_owner(Handle handle) noexcept {
        if (free_head_ == no_entry) {
            const auto id = owners_.size();
            owners_.emplace_back(std::move(handle));
            return (id << 1) | 1;
        }
        const auto id    = free_head_;
        auto&      owner = owners_[id];
        free_head_       = *std::get_if<std::size_t>(&owner);
        owner            = std::move(handle);
        --free_count_;
        return (id << 1) | 1;
    }

    void release(Id id) noexcept {
        const auto slot = index(id);
        if (external(id)) {
            owners_[slot] = free_head_;
            free_head_    = slot;
            ++free_count_;
        } else {
            pages_.release(slot);
            const auto page = slot / Pages::page_size;
            if (--page_counts_[page] == 0) { pages_.release_page(page); }
        }
    }

    [[nodiscard]] Handle extract(Id id) noexcept {
        const auto slot = index(id);
        if (external(id)) {
            auto&  owner  = owners_[slot];
            Handle result = std::move(*std::get_if<Handle>(&owner));
            owner         = free_head_;
            free_head_    = slot;
            ++free_count_;
            return result;
        }
        Handle     result = pages_.extract(slot);
        const auto page   = slot / Pages::page_size;
        if (--page_counts_[page] == 0) { pages_.release_page(page); }
        return result;
    }

    [[nodiscard]] Handle handle(Id id) noexcept {
        return external(id) ? (*std::get_if<Handle>(&owners_[index(id)])) :
                              pages_.handle(index(id));
    }
    [[nodiscard]] T& value(Id id) noexcept {
        return external(id) ? *(*std::get_if<Handle>(&owners_[index(id)])) :
                              pages_.value(index(id));
    }
    [[nodiscard]] const T& value(Id id) const noexcept {
        if (external(id)) { return *(*std::get_if<Handle>(&owners_[index(id)])); }
        return pages_.value(index(id));
    }
};

}   // namespace detail

/// Normalized C++ slice descriptor over a `PyVec`.
///
/// Language bindings must normalize negative indices and out-of-bounds
/// endpoints (for example, Python's `slice.indices(len)`) before calling
/// `PyVec` slice methods:
///
/// - `step` must be non-zero; a negative `step` walks backward from `start`.
/// - When `count == 0`, `start` may be any index in `[0, size()]`.
/// - When `count > 0`, `start` and every visited index `start + i * step` for
///   `0 <= i < count` must lie in `[0, size())`.
struct Slice {
    /// Index of the first selected element (or insertion point when `count == 0`).
    std::size_t start = 0;
    /// Number of elements selected by the slice.
    std::size_t count = 0;
    /// Signed stride between consecutive selected indices; must not be `0`.
    std::ptrdiff_t step = 1;

    [[nodiscard]] bool operator==(const Slice&) const noexcept = default;
};

/// Contiguous-until-shared mutable sequence with stable owning handles.
///
/// `PyVec<T>` stores values in a contiguous `std::vector<T>` until an operation
/// takes owning handles (`at_shared()`, `handles()`, `slice_shared()`) or
/// writes them (`set_shared()`, `insert_shared()`, `push_back_shared()`).
/// Inserts, removals and reorders on flat storage edit the vector directly.
/// `try_flatten()` returns to contiguous storage once no handle outside the
/// sequence remains.
///
/// ### Element requirements
/// - `T` must be addressable (`bool` is rejected because `std::vector<bool>`
///   does not expose `T&` / `T*`).
/// - `T` must be copy-constructible or nothrow move-constructible so flat-to-paged
///   promotion preserves strong exception safety.
///
/// ### Lifetimes and aliasing
/// - Value operations (`push_back()`, `emplace_back()`, `insert()`, `append_range()`,
///   copy construction, copy assignment) create independent elements.
/// - Shared operations (`at_shared()`, `set_shared()`, `*_shared()`, `shallow_copy()`)
///   preserve aliases through `handle_type` (`std::shared_ptr<T>`).
/// - `reverse()` and `permute()` rearrange slots. `sort()` rearranges slots in
///   paged or indirect storage and sorts values while flat. Existing handles
///   remain bound to the same objects. Generic algorithms that assign through
///   `iterator` mutate values inside existing slots (and therefore all aliases).
/// - References, `flat_data()` / `flat_span()`, and iterators expire on the next
///   structural mutation or storage promotion. Owning handles survive all
///   container mutations and container destruction.
///
/// ### Thread safety
/// Concurrent mutation of a `PyVec`, or concurrent access to any shared mutable
/// element across threads, requires external synchronization. Releasing owning
/// handles on another thread is safe.
///
/// @code
/// pyvec::PyVec<int> values{3, 1, 2};
/// auto first = values.at_shared(0);
/// values.sort();
/// values.push_back_shared(first);
/// *first = 9;
/// // values is now [1, 2, 9, 9]
/// @endcode
template<typename T>
class PyVec {
    static_assert(!std::is_same_v<T, bool>, "flat storage requires an addressable vector element");
    static_assert(
        std::is_copy_constructible_v<T> || std::is_nothrow_move_constructible_v<T>,
        "stable handles require copy construction or a nonthrowing move"
    );

public:
    using value_type      = T;
    using handle_type     = std::shared_ptr<T>;
    using size_type       = std::size_t;
    using difference_type = std::ptrdiff_t;
    using reference       = T&;
    using const_reference = const T&;
    using pointer         = T*;
    using const_pointer   = const T*;

private:
    using Pages = detail::PagedValues<T>;
    using Order = detail::IndirectOrder<T>;
    using Id    = typename Order::Id;
    using Flat  = std::vector<T>;
    std::variant<Flat, Pages, Order> storage_;

    [[nodiscard]] Flat*        flat() noexcept { return std::get_if<Flat>(&storage_); }
    [[nodiscard]] const Flat*  flat() const noexcept { return std::get_if<Flat>(&storage_); }
    [[nodiscard]] Pages*       direct() noexcept { return std::get_if<Pages>(&storage_); }
    [[nodiscard]] const Pages* direct() const noexcept { return std::get_if<Pages>(&storage_); }
    [[nodiscard]] Order&       indirect() noexcept { return *std::get_if<Order>(&storage_); }
    [[nodiscard]] const Order& indirect() const noexcept { return *std::get_if<Order>(&storage_); }

    template<typename Self, typename F>
    static void for_each_impl(Self& self, F& f) {
        if (auto* values = self.flat()) {
            for (auto& value : *values) { f(value); }
        } else if (auto* pages = self.direct()) {
            pages->for_each(f);
        } else {
            auto& order = self.indirect();
            for (const auto id : order.order()) { f(order.value(id)); }
        }
    }

    // Two-phase storage promotion guard. Stages all allocations and potentially
    // throwing copies in unpublished storage so one or two sequences can
    // prepare a mutation before either calls commit() noexcept.
    class Promotion {
        PyVec& list_;
        Pages  pages_;
        Order  order_;
        bool   prepared_      = false;
        bool   request_order_ = false;

        [[nodiscard]] Pages& pages() {
            if (auto* existing = list_.direct()) { return *existing; }
            if (!prepared_) {
                pages_.prepare(*list_.flat());
                prepared_ = true;
            }
            return pages_;
        }

    public:
        explicit Promotion(PyVec& list) : list_(list) {}

        [[nodiscard]] Order& order(std::size_t capacity, std::size_t owners = 0) {
            if (std::holds_alternative<Order>(list_.storage_)) {
                auto& existing = list_.indirect();
                existing.grow(capacity);
                existing.reserve_owners(owners);
                return existing;
            }
            const auto& p = pages();
            order_.prepare_pages(p.size(), capacity);
            order_.reserve_owners(owners);
            request_order_ = true;
            return order_;
        }

        [[nodiscard]] Order& order_unfilled(std::size_t capacity, bool zero_counts = false) {
            const auto& p = pages();
            order_.prepare_pages_unfilled(p.size(), capacity, zero_counts);
            request_order_ = true;
            return order_;
        }

        [[nodiscard]] Pages& prepare_pages_for_sharing() { return pages(); }

        void prepare_sharing() {
            if (list_.flat() && !list_.empty()) { static_cast<void>(pages()); }
        }

        void commit() noexcept {
            if (prepared_) { pages_.finish(*list_.flat()); }
            if (request_order_) {
                order_.adopt_pages(prepared_ ? std::move(pages_) : std::move(*list_.direct()));
                list_.storage_ = std::move(order_);
            } else if (prepared_) {
                list_.storage_ = std::move(pages_);
            }
        }
    };

    template<bool Const, bool Share = false>
    class Iterator {
        using List            = std::conditional_t<Const, const PyVec, PyVec>;
        List*          list_  = nullptr;
        std::ptrdiff_t index_ = 0;
        friend class PyVec;
        template<bool, bool>
        friend class Iterator;

        Iterator(List* list, std::size_t index) noexcept :
            list_(list), index_(static_cast<std::ptrdiff_t>(index)) {}

    public:
        using value_type      = std::conditional_t<Share, handle_type, T>;
        using difference_type = std::ptrdiff_t;
        using reference
            = std::conditional_t<Share, handle_type, std::conditional_t<Const, const T&, T&>>;
        using iterator_concept = std::random_access_iterator_tag;
        using iterator_category
            = std::conditional_t<Share, std::input_iterator_tag, std::random_access_iterator_tag>;
        using pointer = std::conditional_t<Share, handle_type, std::add_pointer_t<reference>>;

        Iterator() = default;
        template<bool Other>
            requires(Const && !Other)
        // As with standard containers, mutable iterators convert to const iterators.
        // NOLINTNEXTLINE(google-explicit-constructor)
        Iterator(const Iterator<Other, Share>& other) noexcept :
            list_(other.list_), index_(other.index_) {}

        [[nodiscard]] reference operator*() const noexcept {
            const auto i = static_cast<std::size_t>(index_);
            if constexpr (Share) {
                return list_->existing_handle(i);
            } else {
                return (*list_)[i];
            }
        }
        [[nodiscard]] pointer operator->() const noexcept {
            if constexpr (Share) {
                return operator*();
            } else {
                return std::addressof(operator*());
            }
        }
        [[nodiscard]] reference operator[](difference_type n) const noexcept {
            return *(*this + n);
        }
        Iterator& operator++() noexcept { return *this += 1; }
        Iterator& operator--() noexcept { return *this -= 1; }
        Iterator  operator++(int) noexcept {
            auto copy = *this;
            ++*this;
            return copy;
        }
        Iterator operator--(int) noexcept {
            auto copy = *this;
            --*this;
            return copy;
        }
        Iterator& operator+=(difference_type n) noexcept {
            index_ += n;
            return *this;
        }
        Iterator& operator-=(difference_type n) noexcept {
            index_ -= n;
            return *this;
        }
        [[nodiscard]] friend Iterator operator+(Iterator it, difference_type n) noexcept {
            return it += n;
        }
        [[nodiscard]] friend Iterator operator+(difference_type n, Iterator it) noexcept {
            return it += n;
        }
        [[nodiscard]] friend Iterator operator-(Iterator it, difference_type n) noexcept {
            return it -= n;
        }
        [[nodiscard]] friend difference_type operator-(Iterator a, Iterator b) noexcept {
            return a.index_ - b.index_;
        }
        [[nodiscard]] auto operator<=>(const Iterator&) const noexcept = default;
    };

    [[nodiscard]] handle_type existing_handle(std::size_t i) noexcept {
        if (auto* pages = direct()) { return pages->handle(i); }
        return indirect().handle(indirect().order()[i]);
    }

    void check_index(std::size_t i) const {
        if (i >= size()) { throw std::out_of_range("pyvec index out of range"); }
    }

    [[nodiscard]] static std::size_t added_size(std::size_t size, std::size_t added) {
        constexpr auto maximum
            = static_cast<std::size_t>(std::numeric_limits<std::ptrdiff_t>::max());
        if (added > maximum - size) { throw std::overflow_error("pyvec size overflow"); }
        return size + added;
    }

    // Computes |slice.step| without signed overflow, including PTRDIFF_MIN.
    [[nodiscard]] static std::size_t stride(Slice slice) noexcept {
        return slice.step > 0 ? static_cast<std::size_t>(slice.step) :
                                static_cast<std::size_t>(-(slice.step + 1)) + 1;
    }

    void check_slice(Slice slice) const {
        if (slice.step == 0) { throw std::invalid_argument("pyvec slice step is zero"); }
        if (slice.count == 0 && slice.start <= size()) { return; }
        check_index(slice.start);
        const auto available = slice.step > 0 ? size() - 1 - slice.start : slice.start;
        if (slice.count - 1 > available / stride(slice)) {
            throw std::out_of_range("pyvec slice out of range");
        }
    }

    [[nodiscard]] static std::size_t slice_index(Slice slice, std::size_t i) noexcept {
        auto offset = i * stride(slice);
        return slice.step > 0 ? slice.start + offset : slice.start - offset;
    }

    static void check_handle(const handle_type& handle) {
        if (!handle || handle.use_count() == 0) {
            throw std::invalid_argument("pyvec requires an owning handle");
        }
    }

    void apply_order(std::span<const std::size_t> indices) {
        if (empty()) { return; }
        if (auto* values = flat()) {
            gather_flat(*values, [indices](std::size_t k) { return indices[k]; });
            return;
        }
        Promotion       pending(*this);
        const auto&     order = pending.order(size()).order();
        std::vector<Id> next;
        next.reserve(size());
        for (auto index : indices) { next.push_back(order[index]); }
        pending.commit();
        indirect().order().swap(next);
    }

    // Replaces flat values with `values[index_at(k)]` for each k. Moves only when
    // moving cannot throw, so a throwing copy leaves `values` unchanged.
    // In-place flat edits keep the strong guarantee only when moves cannot throw;
    // otherwise the edited sequence is built in a new vector and swapped in.
    static constexpr bool flat_edits_in_place
        = std::is_nothrow_move_constructible_v<T> && std::is_nothrow_move_assignable_v<T>;

    // Removes every flat value whose original index satisfies `remove`, which
    // must not throw.
    template<typename Remove>
    static void erase_flat(Flat& values, Remove remove) {
        if constexpr (flat_edits_in_place) {
            std::size_t write = 0;
            for (std::size_t i = 0; i < values.size(); ++i) {
                if (remove(i)) { continue; }
                if (write != i) { values[write] = std::move(values[i]); }
                ++write;
            }
            values.erase(values.begin() + static_cast<std::ptrdiff_t>(write), values.end());
        } else {
            Flat next;
            next.reserve(values.size());
            for (std::size_t i = 0; i < values.size(); ++i) {
                if (!remove(i)) { next.push_back(std::move_if_noexcept(values[i])); }
            }
            values.swap(next);
        }
    }

    static void insert_flat(Flat& values, std::size_t pos, T&& value) {
        if constexpr (flat_edits_in_place) {
            values.insert(values.begin() + static_cast<std::ptrdiff_t>(pos), std::move(value));
        } else {
            Flat next;
            next.reserve(values.size() + 1);
            for (std::size_t i = 0; i < pos; ++i) {
                next.push_back(std::move_if_noexcept(values[i]));
            }
            next.push_back(std::move_if_noexcept(value));
            for (std::size_t i = pos; i < values.size(); ++i) {
                next.push_back(std::move_if_noexcept(values[i]));
            }
            values.swap(next);
        }
    }

    template<typename IndexAt>
    static void gather_flat(Flat& values, IndexAt index_at) {
        Flat next;
        next.reserve(values.size());
        for (std::size_t k = 0; k < values.size(); ++k) {
            next.push_back(std::move_if_noexcept(values[index_at(k)]));
        }
        values.swap(next);
    }

    void erase_indirect(std::size_t i) noexcept {
        auto&      state = indirect();
        auto&      slots = state.order();
        const auto id    = slots[i];
        if (i + 1 == slots.size()) {
            slots.pop_back();
        } else {
            slots.erase(slots.begin() + static_cast<std::ptrdiff_t>(i));
        }
        state.release(id);
    }

    // Compacts the indirect order table in a single pass and releases one owner
    // per removed slot. `remove` is invoked with original pre-compaction indices.
    template<typename Remove>
    void compact(Remove remove) {
        if (empty()) { return; }
        if (auto* values = flat()) {
            erase_flat(*values, remove);
            return;
        }
        Promotion pending(*this);
        static_cast<void>(pending.order(size()));
        pending.commit();
        auto&       state = indirect();
        auto&       slots = state.order();
        std::size_t write = 0;
        for (std::size_t read = 0; read < slots.size(); ++read) {
            const auto id = slots[read];
            if (remove(read)) {
                state.release(id);
            } else {
                slots[write++] = id;
            }
        }
        slots.resize(write);
    }

    T& insert_handle(std::size_t pos, handle_type handle) {
        const auto next_size = added_size(size(), 1);
        if (auto* state = std::get_if<Order>(&storage_)) {
            state->grow(next_size);
            state->reserve_owners(1);
        } else {
            Promotion pending(*this);
            static_cast<void>(pending.order(next_size, 1));
            pending.commit();
        }
        auto&      value = *handle;
        auto&      state = indirect();
        auto&      slots = state.order();
        const auto id    = state.add_owner(std::move(handle));
        if (pos == slots.size()) {
            slots.push_back(id);
        } else {
            slots.insert(slots.begin() + static_cast<std::ptrdiff_t>(pos), id);
        }
        return value;
    }

    template<bool SelfAlias = false, typename Source>
    void assign_slice(
        Slice       slice,
        std::size_t count,
        Source      source,
        Promotion&  destination,
        Promotion*  other = nullptr
    ) {
        check_slice(slice);
        if (slice.step != 1 && count != slice.count) {
            throw std::invalid_argument("pyvec extended slice size mismatch");
        }
        if (slice.count == 0 && count == 0) { return; }
        const auto next_size = added_size(size() - slice.count, count);
        auto&      staged    = destination.order(std::max(size(), next_size), count);
        auto&      original  = staged.order();
        if (other && count != 0) { other->prepare_sharing(); }
        // Reserve every slot, owner table entry, and scratch vector before either
        // commit so the post-commit mutation phase is completely noexcept.
        std::vector<handle_type> replacements;
        if constexpr (SelfAlias) { replacements.reserve(count); }
        std::vector<Id> replaced;
        if (slice.count != 0) {
            replaced.reserve(slice.count);
            for (std::size_t i = 0; i < slice.count; ++i) {
                replaced.push_back(original[slice_index(slice, i)]);
            }
        }
        if (other) { other->commit(); }
        destination.commit();
        auto& state = indirect();
        auto& slots = state.order();
        if constexpr (SelfAlias) {
            // Snapshot incoming handles before mutating `slots` so self-replacement
            // sees original slots.
            for (std::size_t i = 0; i < count; ++i) { replacements.push_back(source(i)); }
        }
        if (slice.step == 1 && slice.count == 0 && slice.start == slots.size()) {
            for (std::size_t i = 0; i < count; ++i) {
                if constexpr (SelfAlias) {
                    slots.push_back(state.add_owner(std::move(replacements[i])));
                } else {
                    slots.push_back(state.add_owner(source(i)));
                }
            }
        } else {
            if (slice.step == 1 && slice.count != count) {
                auto first = slots.begin() + static_cast<std::ptrdiff_t>(slice.start);
                first      = slots.erase(first, first + static_cast<std::ptrdiff_t>(slice.count));
                slots.insert(first, count, 0);
            }
            for (std::size_t i = 0; i < count; ++i) {
                const auto target = slice.step == 1 ? slice.start + i : slice_index(slice, i);
                if constexpr (SelfAlias) {
                    slots[target] = state.add_owner(std::move(replacements[i]));
                } else {
                    slots[target] = state.add_owner(source(i));
                }
            }
        }
        for (auto id : replaced) { state.release(id); }
    }

    template<typename... Args>
    T& emplace_back_non_flat(Args&&... args) {
        if (auto* pages = direct(); pages != nullptr && pages->can_append()) {
            return pages->emplace_back(std::forward<Args>(args)...);
        }
        return insert_handle(size(), make_handle<T>(std::forward<Args>(args)...));
    }

    void append_span(std::span<const T> values) {
        if (values.empty()) { return; }
        if (auto* dest = flat()) {
            const auto before    = dest->size();
            const auto next_size = added_size(before, values.size());
            if (next_size <= dest->capacity()) {
                try {
                    for (const auto& value : values) { dest->emplace_back(value); }
                } catch (...) {
                    while (dest->size() > before) { dest->pop_back(); }
                    throw;
                }
                return;
            }
            const auto growth = std::min(dest->max_size() - dest->capacity(), dest->capacity() / 2);
            const auto capacity = std::max(next_size, dest->capacity() + growth);
            if constexpr (std::is_nothrow_move_constructible_v<T>) {
                // Stage copies before reserving so a self-referencing span stays
                // valid across reallocation and a throwing copy leaves dest untouched.
                Flat copies(values.begin(), values.end());
                dest->reserve(capacity);
                for (auto& value : copies) { dest->emplace_back(std::move(value)); }
            } else {
                Flat next;
                next.reserve(capacity);
                for (const auto& value : *dest) { next.emplace_back(value); }
                for (const auto& value : values) { next.emplace_back(value); }
                dest->swap(next);
            }
        } else {
            std::vector<handle_type> handles;
            handles.reserve(values.size());
            for (const auto& value : values) { handles.push_back(make_handle<T>(value)); }
            extend_shared(handles);
        }
    }

public:
    /// Random-access mutable value iterator; invalidated on structural mutation.
    using iterator = Iterator<false>;
    /// Random-access read-only value iterator; invalidated on structural mutation.
    using const_iterator = Iterator<true>;
    /// Reverse mutable value iterator.
    using reverse_iterator = std::reverse_iterator<iterator>;
    /// Reverse read-only value iterator.
    using const_reverse_iterator = std::reverse_iterator<const_iterator>;
    /// Random-access iterator yielding owning `handle_type` copies per slot.
    using shared_iterator = Iterator<false, true>;

    /// Constructs an empty flat sequence.
    PyVec() = default;

    /// Takes ownership of an existing `std::vector<T>` in O(1) without copying.
    ///
    /// Starts in flat storage with `flat_data()` / `flat_span()` pointing to
    /// the transferred buffer.
    explicit PyVec(std::vector<T>&& values) noexcept { *flat() = std::move(values); }

    /// Constructs a flat sequence from an initializer list.
    PyVec(std::initializer_list<T> values)
        requires std::is_copy_constructible_v<T>
    {
        *flat() = Flat(values);
    }

    /// Deep-copies all elements from `other` into a fresh flat sequence.
    ///
    /// Aliases within `other` are detached: each element is independently
    /// copy-constructed.
    PyVec(const PyVec& other)
        requires std::is_copy_constructible_v<T>
    {
        if (const auto* src = other.flat()) {
            *flat() = *src;
            return;
        }
        auto& values = *flat();
        values.reserve(other.size());
        for (const auto& element : other) { values.emplace_back(element); }
    }

    /// Moves storage from `other` in O(1), leaving `other` empty and flat.
    /// Owning handles into `other`'s elements remain valid.
    PyVec(PyVec&& other) noexcept { swap(other); }

    /// Deep-copies `other` into a fresh flat sequence with strong exception safety.
    PyVec& operator=(const PyVec& other)
        requires std::is_copy_constructible_v<T>
    {
        if (this != &other) { PyVec(other).swap(*this); }
        return *this;
    }

    /// Replaces this sequence's storage with `other`'s in O(1) without
    /// invalidating existing owning handles.
    PyVec& operator=(PyVec&& other) noexcept {
        if (this != &other) { PyVec(std::move(other)).swap(*this); }
        return *this;
    }

    /// Moves out the underlying `std::vector<T>` in O(1) if the sequence is
    /// still flat, leaving `*this` empty and flat; returns `std::nullopt` once
    /// promoted.
    [[nodiscard]] std::optional<std::vector<T>> extract_flat() && noexcept {
        if (auto* values = flat()) {
            std::vector<T> result = std::move(*values);
            values->clear();
            return result;
        }
        return std::nullopt;
    }

    /// Returns the number of elements in the sequence.
    [[nodiscard]] std::size_t size() const noexcept {
        if (const auto* values = flat()) { return values->size(); }
        if (const auto* pages = direct()) { return pages->size(); }
        return indirect().order().size();
    }

    /// Returns `true` if the sequence contains no elements.
    [[nodiscard]] bool empty() const noexcept { return size() == 0; }

    /// Copies all elements in logical order into `dst`.
    ///
    /// @throws std::invalid_argument if `dst.size() != size()`.
    void copy_to(std::span<T> dst) const
        requires(std::copy_constructible<T> && std::is_copy_assignable_v<T>)
    {
        const auto count = size();
        if (dst.size() != count) {
            throw std::invalid_argument("PyVec::copy_to destination size mismatch");
        }
        if (count == 0) { return; }

        if (const auto* values = flat()) {
            std::copy_n(values->data(), values->size(), dst.data());
        } else if (const auto* pages = direct()) {
            pages->copy_to(dst);
        } else {
            indirect().copy_to(dst);
        }
    }

    /// Returns a contiguous `std::vector<T>` containing independent copies of
    /// all elements in order.
    [[nodiscard]] std::vector<T> to_vector() const
        requires std::is_copy_constructible_v<T>
    {
        if (const auto* values = flat()) { return std::vector<T>(*values); }
        const auto count = size();
        if (count == 0) { return {}; }

        std::vector<T> out;
        out.reserve(count);
        if constexpr (Pages::is_direct_array && std::copyable<T>) {
            if (const auto* pages = direct()) {
                pages->append_to(out);
            } else {
                indirect().append_to(out);
            }
        } else {
            for_each([&](const T& value) { out.push_back(value); });
        }
        return out;
    }

    /// Invokes `f(const T&)` for each element in order, dispatching on storage
    /// mode once. `f` must not structurally mutate this sequence.
    template<class F>
    void for_each(F&& f) const {
        for_each_impl(*this, f);
    }

    /// Invokes `f(T&)` for each element in order, dispatching on storage mode
    /// once. `f` may mutate elements in place (visible through aliases), but
    /// must not structurally mutate or promote this sequence.
    template<class F>
    void for_each(F&& f) {
        for_each_impl(*this, f);
    }

    /// Invokes `f` with non-empty, genuine contiguous `std::span<const T>`
    /// segments covering all elements in order.
    ///
    /// Requires `Pages::is_direct_array` (small, trivially copyable,
    /// nothrow-default-constructible `T`). Yields one span while flat, one per
    /// page in paged storage, and maximal within-page runs (or single-element
    /// spans for external handles) in indirect storage. `f` must not
    /// structurally mutate this sequence.
    template<class F>
    void for_each_segment(F&& f) const
        requires Pages::is_direct_array
    {
        if (const auto* values = flat()) {
            if (!values->empty()) { f(std::span<const T>(*values)); }
        } else if (const auto* pages = direct()) {
            pages->for_each_segment(f);
        } else {
            indirect().for_each_segment(f);
        }
    }

    /// Reserves slot or page capacity for at least `capacity` elements in the
    /// current storage mode.
    void reserve(std::size_t capacity) {
        if (auto* values = flat()) {
            values->reserve(capacity);
        } else if (auto* pages = direct()) {
            pages->reserve(capacity);
        } else {
            indirect().reserve(capacity);
        }
    }

    /// Exchanges storage with `other` in O(1). Owning handles remain valid.
    void swap(PyVec& other) noexcept { storage_.swap(other.storage_); }

    /// ADL swap.
    friend void swap(PyVec& a, PyVec& b) noexcept { a.swap(b); }

    /// Returns `true` while the sequence uses contiguous `std::vector<T>` storage.
    [[nodiscard]] bool is_flat() const noexcept { return flat() != nullptr; }

    /// Moves the values back into contiguous storage when nothing outside this
    /// sequence can observe their addresses, and returns whether the sequence
    /// is flat afterwards.
    ///
    /// Flattening requires that every page, cell and owning handle the sequence
    /// holds is referenced only by this sequence (the current thread's pin-page
    /// cache does not count) and that no two slots share one object. Otherwise
    /// it returns `false` and leaves the storage unchanged, so callers may try
    /// before any bulk operation. A `false` result may be conservative: handles
    /// from `make_handle()` share a pin page with every handle allocated next to
    /// them, and one live neighbour blocks the whole page.
    ///
    /// Slots that share one object are found through their shared control
    /// block, so a handle passed to `set_shared()` and similar writes must be
    /// owned by its own control block. A handle aliasing an object through an
    /// unrelated owner already breaks lifetime guarantees and is not detected.
    ///
    /// Costs O(1) when already flat. Otherwise it scans the holders, groups
    /// shared holders by control block, and checks slots with shared holders
    /// for duplicate objects. It moves values with `std::move_if_noexcept`; if
    /// a copy throws, the storage is unchanged.
    [[nodiscard]] bool try_flatten() {
        if (is_flat()) { return true; }
        const auto all_owners = [this](auto check) {
            if (const auto* pages = direct()) { return pages->all_owners(check); }
            return indirect().all_owners(check);
        };
        const auto  is_shared    = [](const auto& owner) { return owner.use_count() > 1; };
        std::size_t shared_count = 0;
        static_cast<void>(all_owners([&](const auto& owner) {
            shared_count += is_shared(owner);
            return true;
        }));
        if (shared_count != 0) {
            std::vector<std::weak_ptr<const void>> shared;
            shared.reserve(shared_count);
            static_cast<void>(all_owners([&](const auto& owner) {
                if (is_shared(owner)) { shared.emplace_back(owner); }
                return true;
            }));
            std::ranges::sort(shared, std::owner_less<>{});

            std::weak_ptr<const void> current_pin_page;
            if constexpr (Pages::is_inline) {
                if (const auto* current = detail::PinPage<T>::current()) {
                    current_pin_page = *current;
                }
            }
            // The thread-local cache keeps one reference to the page it is
            // still filling; that page's unused slots are never handed out
            // again for values already stored here, so the reference is
            // harmless.
            for (auto first = shared.begin(); first != shared.end();) {
                const auto& owner = *first;
                auto        last  = first + 1;
                while (last != shared.end() && !owner.owner_before(*last)) { ++last; }
                const bool cached = !owner.owner_before(current_pin_page)
                                    && !current_pin_page.owner_before(owner);
                if (owner.use_count() != last - first + cached) { return false; }
                first = last;
            }
            if (!direct() && !indirect().has_distinct_values()) { return false; }
        }

        Flat values;
        values.reserve(size());
        for (auto& value : *this) { values.push_back(std::move_if_noexcept(value)); }
        storage_ = std::move(values);
        return true;
    }

    /// Returns a contiguous `std::span<T>` view while `is_flat()`, or
    /// `std::nullopt` once promoted to paged or indirect storage.
    [[nodiscard]] std::optional<std::span<T>> flat_span() noexcept {
        if (auto* values = flat()) { return std::span<T>(*values); }
        return std::nullopt;
    }

    /// @copydoc flat_span()
    [[nodiscard]] std::optional<std::span<const T>> flat_span() const noexcept {
        if (const auto* values = flat()) { return std::span<const T>(*values); }
        return std::nullopt;
    }

    /// Returns a pointer to the contiguous element buffer when `is_flat()`, or
    /// `nullptr` once promoted to paged or indirect storage.
    ///
    /// May also return `nullptr` for an empty flat sequence; prefer `flat_span()`
    /// to distinguish an empty flat sequence from a promoted one. The pointer
    /// expires on the next flat reallocation or storage promotion.
    [[nodiscard]] T* flat_data() noexcept { return is_flat() ? flat()->data() : nullptr; }

    /// @copydoc flat_data()
    [[nodiscard]] const T* flat_data() const noexcept {
        return is_flat() ? flat()->data() : nullptr;
    }

    /// Unchecked element access. Precondition: `i < size()`.
    [[nodiscard]] T& operator[](std::size_t i) noexcept {
        if (auto* values = flat()) { return (*values)[i]; }
        if (auto* pages = direct()) { return pages->value(i); }
        return indirect().value(indirect().order()[i]);
    }

    /// @copydoc operator[]()
    [[nodiscard]] const T& operator[](std::size_t i) const noexcept {
        if (const auto* values = flat()) { return (*values)[i]; }
        if (const auto* pages = direct()) { return pages->value(i); }
        return indirect().value(indirect().order()[i]);
    }

    /// Bounds-checked element access.
    /// @throws std::out_of_range if `i >= size()`.
    [[nodiscard]] T& at(std::size_t i) {
        check_index(i);
        return (*this)[i];
    }

    /// @copydoc at()
    [[nodiscard]] const T& at(std::size_t i) const {
        check_index(i);
        return (*this)[i];
    }

    /// Unchecked access to the first element. Precondition: `!empty()`.
    [[nodiscard]] T& front() noexcept { return (*this)[0]; }

    /// @copydoc front()
    [[nodiscard]] const T& front() const noexcept { return (*this)[0]; }

    /// Unchecked access to the last element. Precondition: `!empty()`.
    [[nodiscard]] T& back() noexcept { return (*this)[size() - 1]; }

    /// @copydoc back()
    [[nodiscard]] const T& back() const noexcept { return (*this)[size() - 1]; }

    /// Returns a random-access iterator to the first element.
    ///
    /// Assigning through a mutable value iterator modifies the element in place
    /// (visible through any existing aliases to that slot) rather than replacing
    /// the slot itself.
    [[nodiscard]] iterator begin() noexcept { return iterator(this, 0); }

    /// Returns a past-the-end value iterator.
    [[nodiscard]] iterator end() noexcept { return iterator(this, size()); }

    /// Returns a read-only iterator to the first element.
    [[nodiscard]] const_iterator begin() const noexcept { return cbegin(); }

    /// Returns a past-the-end read-only iterator.
    [[nodiscard]] const_iterator end() const noexcept { return cend(); }

    /// @copydoc begin() const
    [[nodiscard]] const_iterator cbegin() const noexcept { return const_iterator(this, 0); }

    /// @copydoc end() const
    [[nodiscard]] const_iterator cend() const noexcept { return const_iterator(this, size()); }

    /// Returns a reverse iterator to the last element.
    [[nodiscard]] reverse_iterator rbegin() noexcept { return reverse_iterator(end()); }

    /// Returns a reverse past-the-end iterator.
    [[nodiscard]] reverse_iterator rend() noexcept { return reverse_iterator(begin()); }

    /// Returns a read-only reverse iterator to the last element.
    [[nodiscard]] const_reverse_iterator rbegin() const noexcept { return crbegin(); }

    /// Returns a read-only reverse past-the-end iterator.
    [[nodiscard]] const_reverse_iterator rend() const noexcept { return crend(); }

    /// @copydoc rbegin() const
    [[nodiscard]] const_reverse_iterator crbegin() const noexcept {
        return const_reverse_iterator(cend());
    }

    /// @copydoc rend() const
    [[nodiscard]] const_reverse_iterator crend() const noexcept {
        return const_reverse_iterator(cbegin());
    }

    /// Returns a random-access iterator yielding owning `handle_type` copies.
    ///
    /// Promotes a non-empty flat sequence to paged storage so every slot has a
    /// stable address. Strong exception safety: if promotion throws, storage is
    /// unchanged.
    [[nodiscard]] shared_iterator share_begin() {
        Promotion pending(*this);
        pending.prepare_sharing();
        pending.commit();
        return shared_iterator(this, 0);
    }

    /// Returns a past-the-end shared-handle iterator.
    ///
    /// Promotes a non-empty flat sequence to paged storage to match
    /// `share_begin()`.
    [[nodiscard]] shared_iterator share_end() {
        static_cast<void>(share_begin());
        return shared_iterator(this, size());
    }

    /// Returns a random-access range view yielding owning `handle_type` copies
    /// for each slot, promoting a non-empty flat sequence once.
    [[nodiscard]] std::ranges::subrange<shared_iterator> handles() {
        auto first = share_begin();
        return {first, shared_iterator(this, size())};
    }

    /// Returns an owning handle (`std::shared_ptr<T>`) to element `i`.
    ///
    /// Symmetric with `at()` and `set_shared()`. Promotes flat storage to paged
    /// storage on first call; the returned handle survives reordering, erasure,
    /// and destruction of this sequence.
    ///
    /// @throws std::out_of_range if `i >= size()`.
    [[nodiscard]] handle_type at_shared(std::size_t i) {
        check_index(i);
        Promotion pending(*this);
        pending.prepare_sharing();
        pending.commit();
        return existing_handle(i);
    }

    /// Replaces slot `i` with the owning handle `handle` and releases the
    /// sequence's previous ownership of that slot.
    ///
    /// Promotes storage to indirect mode if needed. Other aliases to the
    /// previous element remain valid until released.
    ///
    /// @throws std::out_of_range if `i >= size()`.
    /// @throws std::invalid_argument if `handle` is null or non-owning (`use_count() == 0`).
    /// @throws std::overflow_error if the indirect owner table reaches its limit.
    void set_shared(std::size_t i, handle_type handle) {
        check_index(i);
        check_handle(handle);
        Promotion pending(*this);
        static_cast<void>(pending.order(size(), 1));
        pending.commit();
        auto& state = indirect();
        auto& id    = state.order()[i];
        state.release(std::exchange(id, state.add_owner(std::move(handle))));
    }

    /// Appends an independent copy of `value` without changing the storage mode.
    void push_back(const T& value) { static_cast<void>(emplace_back(value)); }

    /// Appends an independent element moved from `value` without changing the
    /// storage mode.
    void push_back(T&& value) { static_cast<void>(emplace_back(std::move(value))); }

    /// Constructs an independent element in place at the end of the sequence.
    ///
    /// Stays in the current storage mode (flat vector, direct page, or
    /// `make_handle<T>` in indirect storage).
    template<typename... Args>
    T& emplace_back(Args&&... args) {
        if (auto* values = flat()) [[likely]] {
            return values->emplace_back(std::forward<Args>(args)...);
        }
        return emplace_back_non_flat(std::forward<Args>(args)...);
    }

    /// Appends an owning handle at the end of the sequence, preserving aliases.
    ///
    /// Promotes storage to indirect mode if needed.
    ///
    /// @throws std::invalid_argument if `handle` is null or non-owning.
    /// @throws std::overflow_error if the resulting size or owner table overflows.
    void push_back_shared(handle_type handle) { insert_shared(size(), std::move(handle)); }

    /// Removes the last element. Precondition: `!empty()`.
    ///
    /// Stays in flat storage when flat (O(1), no promotion); promotes from
    /// paged to indirect storage so existing external handles remain safe.
    void pop_back() {
        if (auto* values = flat()) {
            values->pop_back();
            return;
        }
        erase(size() - 1);
    }

    /// Inserts an independent copy of `value` at index `pos`.
    ///
    /// Flat storage stays flat. Otherwise appending at `pos == size()` stays in
    /// the current storage mode and inserting before the end promotes to
    /// indirect storage.
    ///
    /// @throws std::out_of_range if `pos > size()`.
    /// @throws std::overflow_error if the resulting size or owner table overflows.
    void insert(std::size_t pos, const T& value) {
        if (pos > size()) { check_index(pos); }
        if (auto* values = flat()) {
            insert_flat(*values, pos, T(value));
            return;
        }
        if (pos == size()) {
            push_back(value);
        } else {
            insert_handle(pos, make_handle<T>(value));
        }
    }

    /// Inserts an independent element moved from `value` at index `pos`.
    ///
    /// Flat storage stays flat. Otherwise appending at `pos == size()` stays in
    /// the current storage mode and inserting before the end promotes to
    /// indirect storage.
    ///
    /// @throws std::out_of_range if `pos > size()`.
    /// @throws std::overflow_error if the resulting size or owner table overflows.
    void insert(std::size_t pos, T&& value) {
        if (pos > size()) { check_index(pos); }
        if (auto* values = flat()) {
            insert_flat(*values, pos, std::move(value));
            return;
        }
        if (pos == size()) {
            push_back(std::move(value));
        } else {
            insert_handle(pos, make_handle<T>(std::move(value)));
        }
    }

    /// Inserts an owning handle at index `pos`, preserving aliases.
    ///
    /// Promotes storage to indirect mode if needed.
    ///
    /// @throws std::out_of_range if `pos > size()`.
    /// @throws std::invalid_argument if `handle` is null or non-owning.
    /// @throws std::overflow_error if the resulting size or owner table overflows.
    void insert_shared(std::size_t pos, handle_type handle) {
        if (pos > size()) { check_index(pos); }
        check_handle(handle);
        insert_handle(pos, std::move(handle));
    }

    /// Removes slot `i` and returns its owning handle.
    ///
    /// Flat storage stays flat; otherwise promotes storage to indirect mode if
    /// needed. Remaining elements keep their relative order and existing handles
    /// remain valid.
    ///
    /// @throws std::out_of_range if `i >= size()`.
    [[nodiscard]] handle_type pop_shared(std::size_t i) {
        check_index(i);
        if (auto* values = flat()) {
            // Copy out unless the erase below moves in place and cannot throw, so a
            // failed erase leaves the popped value intact.
            auto handle = [&] {
                if constexpr (flat_edits_in_place || !std::is_copy_constructible_v<T>) {
                    return make_handle<T>(std::move((*values)[i]));
                } else {
                    return make_handle<T>(std::as_const((*values)[i]));
                }
            }();
            erase_flat(*values, [i](std::size_t k) { return k == i; });
            return handle;
        }
        if (!std::holds_alternative<Order>(storage_)) {
            Promotion pending(*this);
            static_cast<void>(pending.order(size()));
            pending.commit();
        }
        auto&      state = indirect();
        auto&      slots = state.order();
        const auto id    = slots[i];
        if (i + 1 == slots.size()) {
            slots.pop_back();
        } else {
            slots.erase(slots.begin() + static_cast<std::ptrdiff_t>(i));
        }
        return state.extract(id);
    }

    /// Removes slot `i` and releases the sequence's ownership of its element.
    ///
    /// Flat storage stays flat; otherwise promotes storage to indirect mode if
    /// needed. Non-trivial or large
    /// elements are destroyed immediately if no external handle remains; small
    /// trivially destructible elements share a page until its last handle exits.
    ///
    /// @throws std::out_of_range if `i >= size()`.
    void erase(std::size_t i) {
        check_index(i);
        if (auto* values = flat()) {
            erase_flat(*values, [i](std::size_t k) { return k == i; });
            return;
        }
        if (!std::holds_alternative<Order>(storage_)) {
            Promotion pending(*this);
            static_cast<void>(pending.order(size()));
            pending.commit();
        }
        erase_indirect(i);
    }

    /// Removes every slot whose element satisfies `pred` and returns the count
    /// removed.
    ///
    /// Evaluates `pred` once per element in order before mutating the sequence.
    /// If `pred` throws, the sequence and its storage mode are unchanged. When
    /// no elements match, storage is not promoted.
    template<typename Pred>
    std::size_t erase_if(Pred pred) {
        const auto n = size();
        if (n == 0) { return 0; }
        const auto                 words = (n + 63) / 64;
        std::vector<std::uint64_t> mask(words, 0);
        std::size_t                removed = 0;
        const auto                 scan    = [&](auto value_at) {
            for (std::size_t w = 0; w < words; ++w) {
                const auto    base  = w * 64;
                const auto    limit = std::min<std::size_t>(64, n - base);
                std::uint64_t bits  = 0;
                for (std::size_t b = 0; b < limit; ++b) {
                    bits |= static_cast<std::uint64_t>(
                                static_cast<bool>(std::invoke(pred, value_at(base + b)))
                            )
                            << b;
                }
                mask[w] = bits;
                removed += static_cast<std::size_t>(std::popcount(bits));
            }
        };
        const auto& self = std::as_const(*this);
        if (const auto* values = self.flat()) {
            scan([values](std::size_t i) -> const T& { return (*values)[i]; });
        } else if (const auto* pages = self.direct()) {
            scan([pages](std::size_t i) -> const T& { return pages->value(i); });
        } else {
            const auto& state = self.indirect();
            scan([&state](std::size_t i) -> const T& { return state.value(state.order()[i]); });
        }
        if (removed == 0) { return 0; }
        if (auto* values = flat()) {
            erase_flat(*values, [&mask](std::size_t i) {
                return ((mask[i / 64] >> (i % 64)) & 1U) != 0;
            });
            return removed;
        }
        const auto kept = n - removed;
        if (auto* state = std::get_if<Order>(&storage_)) {
            auto&       slots = state->order();
            std::size_t write = 0;
            for (std::size_t w = 0; w < words; ++w) {
                const auto    base  = w * 64;
                const auto    limit = std::min<std::size_t>(64, n - base);
                std::uint64_t rem   = mask[w];
                while (rem != 0) {
                    state->release(slots[base + static_cast<std::size_t>(std::countr_zero(rem))]);
                    rem &= rem - 1;
                }
                std::uint64_t keep = ~mask[w];
                for (std::size_t b = 0; b < limit; ++b) {
                    slots[write] = slots[base + b];
                    write += static_cast<std::size_t>(keep & 1U);
                    keep >>= 1;
                }
            }
            slots.resize(write);
            return removed;
        }
        Promotion pending(*this);
        static_cast<void>(pending.order_unfilled(kept + 1, true));
        pending.commit();
        auto& state  = indirect();
        auto& slots  = state.order();
        auto& pages  = state.pages();
        auto& counts = state.page_counts();
        slots.resize(kept + 1);
        std::size_t write = 0;
        for (std::size_t w = 0; w < words; ++w) {
            const auto base  = w * 64;
            const auto limit = std::min<std::size_t>(64, n - base);
            if constexpr (!Pages::is_inline) {
                std::uint64_t rem = mask[w];
                while (rem != 0) {
                    pages.release(base + static_cast<std::size_t>(std::countr_zero(rem)));
                    rem &= rem - 1;
                }
            }
            std::uint64_t keep = ~mask[w];
            for (std::size_t b = 0; b < limit; ++b) {
                const auto pos = base + b;
                const auto bit = static_cast<std::size_t>(keep & 1U);
                slots[write]   = pos << 1;
                write += bit;
                counts[pos / Pages::page_size] += bit;
                keep >>= 1;
            }
        }
        slots.resize(write);
        for (std::size_t p = 0; p < counts.size(); ++p) {
            if (counts[p] == 0) { pages.release_page(p); }
        }
        return removed;
    }

    /// Removes all elements and releases the sequence's page and handle owners.
    ///
    /// Preserves the current storage mode (a promoted sequence does not demote
    /// back to flat storage). External handles keep their objects alive.
    void clear() noexcept {
        if (auto* values = flat()) {
            values->clear();
        } else if (auto* pages = direct()) {
            *pages = Pages{};
        } else {
            indirect() = Order{};
        }
    }

    /// Appends independent elements constructed from `range`.
    ///
    /// Preserves flat storage when already flat, reuses reserved capacity when
    /// sufficient, and supports contiguous spans aliasing this sequence's own
    /// flat buffer. Strong exception safety: if copying or allocation throws,
    /// the sequence keeps its original elements and size.
    ///
    /// @throws std::overflow_error if the resulting size exceeds `PTRDIFF_MAX`.
    template<std::ranges::input_range R>
        requires std::constructible_from<T, std::ranges::range_reference_t<R>>
    void append_range(R&& range) {
        if constexpr (
            std::ranges::contiguous_range<R>
            && std::same_as<std::remove_cv_t<std::ranges::range_value_t<R>>, T>
            && std::is_lvalue_reference_v<std::ranges::range_reference_t<R>>
            && std::is_copy_constructible_v<T>
        ) {
            append_span(std::span<const T>(std::ranges::data(range), std::ranges::size(range)));
            return;
        }
        if (auto* dest = flat()) {
            Flat staged;
            if constexpr (std::ranges::sized_range<R>) {
                const auto count = static_cast<std::size_t>(std::ranges::size(range));
                if (count == 0) { return; }
                static_cast<void>(added_size(dest->size(), count));
                staged.reserve(count);
            }
            for (auto&& element : range) {
                staged.emplace_back(std::forward<decltype(element)>(element));
            }
            if (staged.empty()) { return; }
            const auto next_size = added_size(dest->size(), staged.size());
            if (next_size > dest->capacity()) {
                const auto growth
                    = std::min(dest->max_size() - dest->capacity(), dest->capacity() / 2);
                const auto capacity = std::max(next_size, dest->capacity() + growth);
                if constexpr (std::is_nothrow_move_constructible_v<T>) {
                    dest->reserve(capacity);
                } else {
                    Flat next;
                    next.reserve(capacity);
                    for (const auto& value : *dest) { next.emplace_back(value); }
                    for (const auto& value : staged) { next.emplace_back(value); }
                    dest->swap(next);
                    return;
                }
            }
            if constexpr (std::is_nothrow_move_constructible_v<T>) {
                for (auto& value : staged) { dest->emplace_back(std::move(value)); }
            } else {
                const auto before = dest->size();
                try {
                    for (const auto& value : staged) { dest->emplace_back(value); }
                } catch (...) {
                    while (dest->size() > before) { dest->pop_back(); }
                    throw;
                }
            }
        } else {
            std::vector<handle_type> handles;
            if constexpr (std::ranges::sized_range<R>) {
                handles.reserve(static_cast<std::size_t>(std::ranges::size(range)));
            }
            for (auto&& element : range) {
                handles.push_back(make_handle<T>(std::forward<decltype(element)>(element)));
            }
            extend_shared(handles);
        }
    }

    /// Appends shared handles to all elements of `other`, preserving aliases.
    ///
    /// Supports self-extension (`&other == this`). Strong exception safety
    /// across both sequences: if promotion or allocation throws, neither
    /// sequence is modified.
    ///
    /// @throws std::overflow_error if the resulting size or owner table overflows.
    void extend_shared(PyVec& other) { replace_slice_shared({size(), 0, 1}, other); }

    /// Appends the owning handles in `handles`, preserving aliases.
    ///
    /// Handles are snapshotted before storage promotion, so `handles` may safely
    /// reference `std::shared_ptr<T>` fields stored inside this sequence's own
    /// flat elements.
    ///
    /// @throws std::invalid_argument if any handle is null or non-owning.
    /// @throws std::overflow_error if the resulting size or owner table overflows.
    void extend_shared(std::span<const handle_type> handles) {
        replace_slice_shared({size(), 0, 1}, handles);
    }

    /// Returns a new sequence sharing owning handles to the elements selected by
    /// `slice`.
    ///
    /// Retains only the pages or owners referenced by selected elements;
    /// unrelated pages can still be freed when this sequence clears or drops
    /// them. An empty slice on a flat sequence returns an empty flat sequence
    /// without promoting either side.
    ///
    /// @throws std::invalid_argument if `slice.step == 0`.
    /// @throws std::out_of_range if `slice` addresses an index outside `[0, size())`.
    [[nodiscard]] PyVec slice_shared(Slice slice) {
        check_slice(slice);
        PyVec result;
        if (slice.count == 0) { return result; }
        if (auto* pages = direct()) {
            if constexpr (Pages::is_inline) {
                if (slice.step == 1 && (slice.start & (Pages::page_size - 1)) == 0) {
                    result.storage_ = pages->slice_aligned(slice.start, slice.count);
                    return result;
                }
            }
            Promotion target(result);
            result.assign_slice(
                {0, 0, 1},
                slice.count,
                [pages, slice](std::size_t i) { return pages->handle(slice_index(slice, i)); },
                target
            );
            return result;
        }
        if constexpr (Pages::is_inline) {
            if (slice.step == 1 && (slice.start & (Pages::page_size - 1)) == 0
                && !std::holds_alternative<Order>(storage_)) {
                Promotion source(*this);
                auto      sliced
                    = source.prepare_pages_for_sharing().slice_aligned(slice.start, slice.count);
                source.commit();
                result.storage_ = std::move(sliced);
                return result;
            }
        }
        Promotion source(*this);
        Promotion target(result);
        result.assign_slice(
            {0, 0, 1},
            slice.count,
            [&](std::size_t i) { return existing_handle(slice_index(slice, i)); },
            target,
            &source
        );
        return result;
    }

    /// Replaces the slots selected by `slice` with shared handles from `other`.
    ///
    /// A unit-step slice (`slice.step == 1`) may change the sequence length.
    /// Extended slices (`slice.step != 1`) require `other.size() == slice.count`.
    /// Supports self-replacement (`&other == this`) with strong exception safety
    /// across both sequences.
    ///
    /// @throws std::invalid_argument if `slice.step == 0` or
    ///         `slice.step != 1 && other.size() != slice.count`.
    /// @throws std::out_of_range if `slice` is out of range.
    /// @throws std::overflow_error if the resulting size or owner table overflows.
    void replace_slice_shared(Slice slice, PyVec& other) {
        Promotion destination(*this);
        if (&other == this) {
            assign_slice<true>(
                slice, size(), [&](std::size_t i) { return existing_handle(i); }, destination
            );
        } else {
            Promotion source(other);
            assign_slice(
                slice,
                other.size(),
                [&](std::size_t i) { return other.existing_handle(i); },
                destination,
                &source
            );
        }
    }

    /// Replaces the slots selected by `slice` with the owning handles in `handles`.
    ///
    /// Unit-step slices (`slice.step == 1`) may resize the sequence; extended
    /// slices require `handles.size() == slice.count`. Incoming handles are
    /// snapshotted before promotion so spans into this sequence's own flat
    /// elements remain valid.
    ///
    /// @throws std::invalid_argument if `slice.step == 0`, any handle is null or
    ///         non-owning, or `slice.step != 1 && handles.size() != slice.count`.
    /// @throws std::out_of_range if `slice` is out of range.
    /// @throws std::overflow_error if the resulting size or owner table overflows.
    void replace_slice_shared(Slice slice, std::span<const handle_type> handles) {
        for (const auto& handle : handles) { check_handle(handle); }
        Promotion pending(*this);
        if (is_flat() && !empty()) {
            // Snapshot handles before promoting *this, in case `handles` points into
            // elements inside our flat buffer that promotion will destroy or relocate.
            std::vector<handle_type> stable_handles(handles.begin(), handles.end());
            assign_slice(
                slice,
                stable_handles.size(),
                [&](std::size_t i) { return std::move(stable_handles[i]); },
                pending
            );
            return;
        }
        assign_slice(slice, handles.size(), [&](std::size_t i) { return handles[i]; }, pending);
    }

    /// Removes all slots selected by `slice` and releases their owners.
    ///
    /// A valid empty slice (`slice.count == 0`) is a no-op and does not promote
    /// storage.
    ///
    /// @throws std::invalid_argument if `slice.step == 0`.
    /// @throws std::out_of_range if `slice` is out of range.
    void erase_slice(Slice slice) {
        check_slice(slice);
        if (slice.count == 0) { return; }
        const auto first = slice.step > 0 ? slice.start : slice_index(slice, slice.count - 1);
        const auto last  = slice.step < 0 ? slice.start : slice_index(slice, slice.count - 1);
        const auto step  = stride(slice);
        compact([&](std::size_t i) { return i >= first && i <= last && (i - first) % step == 0; });
    }

    /// Stably sorts the sequence according to strict weak ordering `comp`.
    ///
    /// Equal elements keep their relative input order. Paged and indirect
    /// storage reorders slots rather than moving or assigning values, so existing
    /// handles stay bound to the same objects. Flat storage has no handles and
    /// replaces its values with a sorted result. Inputs with fewer than two
    /// elements or already ordered according to `comp` return without promoting
    /// storage.
    ///
    /// Strong exception safety: if `comp` or allocation throws, the sequence's
    /// layout, order, and values remain unchanged.
    template<typename Compare = std::less<>>
    void sort(Compare comp = {}) {
        const auto count = size();
        if (count < 2) { return; }
        const auto dispatch = [&](auto fn) {
            const auto& self = std::as_const(*this);
            if (const auto* values = self.flat()) {
                return fn([values](std::size_t idx) -> const T& { return (*values)[idx]; });
            }
            if (const auto* pages = self.direct()) {
                return fn([pages](std::size_t idx) -> const T& { return pages->value(idx); });
            }
            const auto& state = self.indirect();
            return fn([&state](std::size_t idx) -> const T& {
                return state.value(state.order()[idx]);
            });
        };
        const bool already_sorted = dispatch([&](auto value_at) {
            for (std::size_t i = 1; i < count; ++i) {
                if (std::invoke(comp, value_at(i), value_at(i - 1))) { return false; }
            }
            return true;
        });
        if (already_sorted) { return; }

        if (auto* values = flat()) {
            if constexpr (std::is_copy_constructible_v<T>) {
                Flat sorted(*values);
                std::stable_sort(sorted.begin(), sorted.end(), comp);
                values->swap(sorted);
            } else {
                std::vector<std::size_t> order(count);
                for (std::size_t i = 0; i < count; ++i) { order[i] = i; }
                std::stable_sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
                    return std::invoke(comp, (*values)[a], (*values)[b]);
                });
                gather_flat(*values, [&](std::size_t k) { return order[k]; });
            }
            return;
        }

        const auto*    existing          = std::get_if<Order>(&storage_);
        constexpr bool inline_sort_value = std::is_trivially_copyable_v<T>
                                           && std::is_copy_constructible_v<T> && sizeof(T) <= 12
                                           && alignof(T) <= 4;
        if constexpr (inline_sort_value) {
            if (!existing && count <= std::numeric_limits<std::uint32_t>::max()) {
                // Pack small trivially copyable values with a 32-bit position (<= 16 B)
                // to avoid pointer chasing across comparisons without increasing peak heap.
                std::vector<std::pair<T, std::uint32_t>> candidates;
                candidates.reserve(count);
                dispatch([&](auto value_at) {
                    for (std::size_t idx = 0; idx < count; ++idx) {
                        candidates.emplace_back(value_at(idx), static_cast<std::uint32_t>(idx));
                    }
                    return 0;
                });
                std::stable_sort(
                    candidates.begin(), candidates.end(), [&](const auto& a, const auto& b) {
                        return std::invoke(comp, a.first, b.first);
                    }
                );
                Promotion pending(*this);
                auto&     staged = pending.order_unfilled(count);
                auto&     slots  = staged.order();
                for (const auto& entry : candidates) {
                    slots.push_back(static_cast<Id>(entry.second) << 1);
                }
                pending.commit();
                return;
            }
        }
        std::vector<std::pair<const T*, Id>> candidates;
        candidates.reserve(count);
        dispatch([&](auto value_at) {
            for (std::size_t idx = 0; idx < count; ++idx) {
                candidates.emplace_back(
                    std::addressof(value_at(idx)), existing ? existing->order()[idx] : idx << 1
                );
            }
            return 0;
        });
        std::stable_sort(candidates.begin(), candidates.end(), [&](const auto& a, const auto& b) {
            return std::invoke(comp, *a.first, *b.first);
        });
        if (existing) {
            auto& slots = indirect().order();
            for (std::size_t idx = 0; idx < count; ++idx) { slots[idx] = candidates[idx].second; }
        } else {
            Promotion pending(*this);
            auto&     staged = pending.order_unfilled(count);
            auto&     slots  = staged.order();
            for (const auto& entry : candidates) { slots.push_back(entry.second); }
            pending.commit();
        }
    }

    /// Reorders slots using gather semantics: new position `k` receives old
    /// slot `indices[k]` (matches `numpy.argsort` / Python `sort(key=...)`).
    ///
    /// Existing handles remain bound to the same objects; flat storage has no
    /// handles and reorders its values in place. No-op on an empty sequence.
    ///
    /// @throws std::invalid_argument if `indices.size() != size()` or `indices`
    ///         is not a permutation of `[0, size())`.
    void permute(std::span<const std::size_t> indices) {
        if (indices.size() != size()) {
            throw std::invalid_argument("pyvec permutation size mismatch");
        }
        std::vector<bool> seen(size());
        for (auto index : indices) {
            if (index >= size() || seen[index]) {
                throw std::invalid_argument("invalid pyvec permutation");
            }
            seen[index] = true;
        }
        apply_order(indices);
    }

    /// Reverses the slot order in place without moving values or invalidating
    /// handles; flat storage has no handles and reverses its values.
    ///
    /// Sequences with fewer than two elements return without promoting storage.
    void reverse() {
        if (size() < 2) { return; }
        if (auto* values = flat()) {
            const auto last = values->size() - 1;
            gather_flat(*values, [last](std::size_t k) { return last - k; });
            return;
        }
        Promotion pending(*this);
        static_cast<void>(pending.order(size()));
        pending.commit();
        auto& slots = indirect().order();
        std::reverse(slots.begin(), slots.end());
    }

    /// Returns a new sequence sharing owning handles to every element of this
    /// sequence, preserving aliases. Equivalent to `slice_shared({0, size(), 1})`.
    [[nodiscard]] PyVec shallow_copy() { return slice_shared({0, size(), 1}); }

    /// Compares two sequences element-by-element by value (`operator==` on `T`).
    [[nodiscard]] friend bool operator==(const PyVec& a, const PyVec& b)
        requires std::equality_comparable<T>
    {
        return std::equal(a.begin(), a.end(), b.begin(), b.end());
    }

    /// Lexicographically compares two sequences element-by-element by value.
    [[nodiscard]] friend auto operator<=>(const PyVec& a, const PyVec& b)
        requires std::three_way_comparable<T>
    {
        return std::lexicographical_compare_three_way(a.begin(), a.end(), b.begin(), b.end());
    }
};

/// Non-member `erase_if` matching C++20 `std::erase_if`.
template<typename T, typename Pred>
std::size_t erase_if(PyVec<T>& vec, Pred pred) {
    return vec.erase_if(std::move(pred));
}

}   // namespace pyvec
