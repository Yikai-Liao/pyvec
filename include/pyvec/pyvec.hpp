// SPDX-License-Identifier: MIT

/// @file pyvec/pyvec.hpp
/// @brief Contiguous-until-shared C++20 sequence with stable owning handles.
///
/// `pyvec::PyVec<T>` behaves like a mutable sequence for language bindings that
/// expose persistent references to elements:
///
/// - **Storage promotion.** A sequence starts in contiguous `std::vector<T>`
///   storage (including O(1) transfer via `PyVec<T>::adopt()`). It promotes
///   lazily to paged storage (`PagedValues`) when owning handles are taken, and
///   to indirect slot storage (`IndirectOrder`) when slots are reordered,
///   erased, or populated with shared handles. Promotion is one-way; deep
///   copies produce a fresh flat sequence.
/// - **Handles vs. borrows.** Owning handles (`std::shared_ptr<T>`) returned by
///   `share()`, `pop()`, `share_begin()`, and `make_pinned<T>()` remain valid
///   across reordering, erasure, and container destruction, and may be released
///   from another thread. References, pointers (`flat_data()`), and iterators
///   borrow until the next structural mutation or storage promotion.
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
#include <cstddef>
#include <functional>
#include <iterator>
#include <limits>
#include <memory>
#include <new>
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
/// calls `make_pinned<T>`.
///
/// @code
/// auto a = pyvec::make_pinned<int>(42);
/// auto b = pyvec::make_pinned<int>(7);
/// *a = 99;
/// @endcode
template<typename T, typename... Args>
[[nodiscard]] std::shared_ptr<T> make_pinned(Args&&... args) {
    if constexpr (
        std::is_trivially_destructible_v<T> && sizeof(T) <= 64
        && !std::is_const_v<T> && !std::is_volatile_v<T>
    ) {
        auto* current = detail::PinPage<T>::current();
        if (current == nullptr) {
            // Destructors of earlier thread_local objects can call make_pinned
            // after PinPage's cache has already been torn down.
            return std::make_shared<T>(std::forward<Args>(args)...);
        }
        if (!*current || (*current)->used == (*current)->slots.size()) {
            *current = std::make_shared_for_overwrite<detail::PinPage<T>>();
        }
        auto page = *current;
        // Reserve the slot before invoking T's constructor: T may re-entrantly
        // call make_pinned<T>, and a throwing constructor leaves an unused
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

private:
    static constexpr bool inline_value = std::is_trivially_destructible_v<T> && sizeof(T) <= 64;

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
    using Slot = std::conditional_t<inline_value, InlineSlot, std::shared_ptr<Cell>>;
    using Page = std::array<Slot, page_size>;

    std::vector<std::shared_ptr<Page>> pages_;
    std::size_t                        size_ = 0;

    [[nodiscard]] Slot& slot(std::size_t i) noexcept {
        return (*pages_[i / page_size])[i % page_size];
    }

    [[nodiscard]] T* address(std::size_t i) noexcept {
        if constexpr (inline_value) {
            return reinterpret_cast<T*>(slot(i).bytes);
        } else {
            return slot(i)->address();
        }
    }

    void allocate_page(std::size_t i) {
        const auto page = i / page_size;
        if (page == pages_.size()) { pages_.push_back(nullptr); }
        if (!pages_[page]) { pages_[page] = std::make_shared_for_overwrite<Page>(); }
    }

    void allocate_slot(std::size_t i) {
        allocate_page(i);
        if constexpr (!inline_value) { slot(i) = std::make_shared_for_overwrite<Cell>(); }
    }

    template<typename... Args>
    T& construct(
        std::size_t i, Args&&... args
    ) noexcept(std::is_nothrow_constructible_v<T, Args...>) {
        auto* object = std::construct_at(address(i), std::forward<Args>(args)...);
        if constexpr (!inline_value) { slot(i)->engaged = true; }
        return *object;
    }

public:
    [[nodiscard]] std::size_t size() const noexcept { return size_; }
    void                      reserve(std::size_t capacity) {
        pages_.reserve(capacity / page_size + (capacity % page_size != 0));
    }

    template<typename... Args>
    T& emplace_back(Args&&... args) {
        allocate_slot(size_);
        auto& object = construct(size_, std::forward<Args>(args)...);
        ++size_;
        return object;
    }

    // Phase 1 of flat-to-paged promotion: performs every allocation and any
    // potentially throwing copy without mutating the source span. Move-only
    // types leave slots unconstructed until finish() runs at commit time.
    void prepare(std::span<T> values) {
        reserve(values.size());
        for (auto& value : values) {
            allocate_slot(size_);
            if constexpr (std::is_copy_constructible_v<T>) {
                construct(size_, std::as_const(value));
            }
            ++size_;
        }
    }

    // Phase 2 of flat-to-paged promotion: relocates move-only values without
    // throwing. Must complete before any value() or handle() call.
    void finish(std::span<T> values) noexcept {
        if constexpr (!std::is_copy_constructible_v<T>) {
            static_assert(std::is_nothrow_move_constructible_v<T>);
            for (std::size_t i = 0; i < size_; ++i) { construct(i, std::move(values[i])); }
        }
    }

    [[nodiscard]] T&       value(std::size_t i) noexcept { return *std::launder(address(i)); }
    [[nodiscard]] const T& value(std::size_t i) const noexcept {
        const auto& entry = (*pages_[i / page_size])[i % page_size];
        if constexpr (inline_value) {
            return *std::launder(reinterpret_cast<const T*>(entry.bytes));
        } else {
            return *entry->value();
        }
    }

    [[nodiscard]] Handle handle(std::size_t i) noexcept {
        if constexpr (inline_value) {
            return Handle(pages_[i / page_size], std::addressof(value(i)));
        } else {
            return Handle(slot(i), slot(i)->value());
        }
    }

    void release(std::size_t i) noexcept {
        if constexpr (!inline_value) { slot(i).reset(); }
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

    [[nodiscard]] static bool external(Id id) noexcept { return (id & 1) != 0; }
    [[nodiscard]] static auto index(Id id) noexcept { return id >> 1; }

public:
    void prepare_pages(std::size_t count, std::size_t capacity) {
        reserve(capacity);
        page_counts_.resize(count / Pages::page_size + (count % Pages::page_size != 0));
        for (std::size_t i = 0; i < count; ++i) {
            order_.push_back(i << 1);
            ++page_counts_[i / Pages::page_size];
        }
    }

    void adopt_pages(Pages&& pages) noexcept { pages_ = std::move(pages); }
    [[nodiscard]] std::vector<Id>&       order() noexcept { return order_; }
    [[nodiscard]] const std::vector<Id>& order() const noexcept { return order_; }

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
};

/// Contiguous-until-shared mutable sequence with stable owning handles.
///
/// `PyVec<T>` stores values in a contiguous `std::vector<T>` until an operation
/// requires stable owning handles (`share()`, `share_begin()`, `slice_shared()`)
/// or indirect slot manipulation (reordering, mid-sequence insertion, erasure,
/// or shared-handle writes).
///
/// ### Element requirements
/// - `T` must be addressable (`bool` is rejected because `std::vector<bool>`
///   does not expose `T&` / `T*`).
/// - `T` must be copy-constructible or nothrow move-constructible so flat-to-paged
///   promotion preserves strong exception safety.
///
/// ### Lifetimes and aliasing
/// - Value operations (`push_back()`, `emplace_back()`, `insert()`, `extend()`,
///   copy construction, copy assignment) create independent elements.
/// - Shared operations (`share()`, `set_shared()`, `*_shared()`, `shallow_copy()`)
///   preserve aliases through `handle_type` (`std::shared_ptr<T>`).
/// - Member reorders (`sort()`, `reverse()`, `permute()`) rearrange slots without
///   moving values or invalidating handles. Generic algorithms that assign
///   through `iterator` mutate the values inside existing slots (and therefore
///   all aliases to those slots).
/// - References, `flat_data()` pointers, and iterators expire on the next
///   structural mutation or storage promotion. Owning handles survive all
///   container mutations and container destruction.
///
/// ### Thread safety
/// Concurrent mutation of a `PyVec`, or concurrent access to any shared mutable
/// element across threads, requires external synchronization. Releasing owning
/// handles on another thread is safe.
///
/// @code
/// auto values = pyvec::PyVec<int>::adopt({3, 1, 2});
/// auto first  = values.share(0);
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
    using value_type  = T;
    using handle_type = std::shared_ptr<T>;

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
            static_cast<void>(pages());
            order_.prepare_pages(list_.size(), capacity);
            order_.reserve_owners(owners);
            request_order_ = true;
            return order_;
        }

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
        using iterator_category = std::random_access_iterator_tag;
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
        Promotion       pending(*this);
        const auto&     order = pending.order(size()).order();
        std::vector<Id> next;
        next.reserve(size());
        for (auto index : indices) { next.push_back(order[index]); }
        pending.commit();
        indirect().order().swap(next);
    }

    void erase_indirect(std::size_t i) noexcept {
        auto&      state = indirect();
        auto&      slots = state.order();
        const auto id    = slots[i];
        slots.erase(slots.begin() + static_cast<std::ptrdiff_t>(i));
        state.release(id);
    }

    // Compacts the indirect order table in a single pass and releases one owner
    // per removed slot. `remove` is invoked with original pre-compaction indices.
    template<typename Remove>
    void compact(Remove remove) {
        if (empty()) { return; }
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

    template<typename MakeHandle>
    T& insert_handle(std::size_t pos, MakeHandle make_handle) {
        Promotion pending(*this);
        static_cast<void>(pending.order(added_size(size(), 1), 1));
        auto  handle = make_handle();
        auto& value  = *handle;
        pending.commit();
        auto& state = indirect();
        auto& slots = state.order();
        slots.insert(
            slots.begin() + static_cast<std::ptrdiff_t>(pos), state.add_owner(std::move(handle))
        );
        return value;
    }

    template<typename Source>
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
        const auto               next_size = added_size(size() - slice.count, count);
        auto&                    staged    = destination.order(std::max(size(), next_size), count);
        auto&                    original  = staged.order();
        std::vector<handle_type> replacements;
        replacements.reserve(count);
        if (other && count != 0) { other->prepare_sharing(); }
        // Reserve every slot, owner table entry, and scratch vector before either
        // commit so the post-commit mutation phase is completely noexcept.
        std::vector<Id> replaced;
        replaced.reserve(slice.count);
        for (std::size_t i = 0; i < slice.count; ++i) {
            replaced.push_back(original[slice_index(slice, i)]);
        }
        if (other) { other->commit(); }
        destination.commit();
        // Source objects now live at stable addresses. Snapshot all incoming
        // handles before mutating `slots` so self-replacement sees original slots.
        for (std::size_t i = 0; i < count; ++i) { replacements.push_back(source(i)); }
        auto& state = indirect();
        auto& slots = state.order();
        if (slice.step == 1) {
            auto first = slots.begin() + static_cast<std::ptrdiff_t>(slice.start);
            first      = slots.erase(first, first + static_cast<std::ptrdiff_t>(slice.count));
            slots.insert(first, count, 0);
        }
        for (std::size_t i = 0; i < count; ++i) {
            slots[slice_index(slice, i)] = state.add_owner(std::move(replacements[i]));
        }
        for (auto id : replaced) { state.release(id); }
    }

public:
    /// Random-access mutable value iterator; invalidated on structural mutation.
    using iterator = Iterator<false>;
    /// Random-access read-only value iterator; invalidated on structural mutation.
    using const_iterator = Iterator<true>;
    /// Random-access iterator yielding owning `handle_type` copies per slot.
    using shared_iterator = Iterator<false, true>;

    /// Constructs an empty flat sequence.
    PyVec() = default;

    /// Deep-copies all elements from `other` into a fresh flat sequence.
    ///
    /// Aliases within `other` are detached: each element is independently
    /// copy-constructed.
    PyVec(const PyVec& other)
        requires std::is_copy_constructible_v<T>
    {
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

    /// Adopts an existing `std::vector<T>` in O(1) without copying elements.
    ///
    /// The returned sequence starts in flat storage with `flat_data()` pointing
    /// to the adopted buffer.
    [[nodiscard]] static PyVec adopt(std::vector<T>&& values) noexcept {
        PyVec result;
        *result.flat() = std::move(values);
        return result;
    }

    /// Returns the number of elements in the sequence.
    [[nodiscard]] std::size_t size() const noexcept {
        if (const auto* values = flat()) { return values->size(); }
        if (const auto* pages = direct()) { return pages->size(); }
        return indirect().order().size();
    }

    /// Returns `true` if the sequence contains no elements.
    [[nodiscard]] bool empty() const noexcept { return size() == 0; }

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

    /// Returns `true` while the sequence uses contiguous `std::vector<T>` storage.
    [[nodiscard]] bool is_flat() const noexcept { return flat() != nullptr; }

    /// Returns a pointer to the contiguous element buffer when `is_flat()`, or
    /// `nullptr` once promoted to paged or indirect storage.
    ///
    /// May also return `nullptr` for an empty flat sequence. The pointer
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

    /// Returns a reference to the first element.
    /// @throws std::out_of_range if `empty()`.
    [[nodiscard]] T& front() { return at(0); }

    /// @copydoc front()
    [[nodiscard]] const T& front() const { return at(0); }

    /// Returns a reference to the last element.
    /// @throws std::out_of_range if `empty()`.
    [[nodiscard]] T& back() { return at(size() - 1); }

    /// @copydoc back()
    [[nodiscard]] const T& back() const { return at(size() - 1); }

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

    /// Returns an owning handle (`std::shared_ptr<T>`) to element `i`.
    ///
    /// Promotes flat storage to paged storage on first call. The returned handle
    /// survives reordering, erasure, and destruction of this sequence.
    ///
    /// @throws std::out_of_range if `i >= size()`.
    [[nodiscard]] handle_type share(std::size_t i) {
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
    /// `make_pinned<T>` in indirect storage).
    template<typename... Args>
    T& emplace_back(Args&&... args) {
        if (auto* values = flat()) { return values->emplace_back(std::forward<Args>(args)...); }
        if (auto* pages = direct()) { return pages->emplace_back(std::forward<Args>(args)...); }
        return insert_handle(size(), [&] { return make_pinned<T>(std::forward<Args>(args)...); });
    }

    /// Appends an owning handle at the end of the sequence, preserving aliases.
    ///
    /// Promotes storage to indirect mode if needed.
    ///
    /// @throws std::invalid_argument if `handle` is null or non-owning.
    /// @throws std::overflow_error if the resulting size or owner table overflows.
    void push_back_shared(handle_type handle) { insert_shared(size(), std::move(handle)); }

    /// Inserts an independent copy of `value` at index `pos`.
    ///
    /// Appending at `pos == size()` stays in the current storage mode; inserting
    /// before the end promotes to indirect storage.
    ///
    /// @throws std::out_of_range if `pos > size()`.
    /// @throws std::overflow_error if the resulting size or owner table overflows.
    void insert(std::size_t pos, const T& value) {
        if (pos > size()) { check_index(pos); }
        if (pos == size()) {
            push_back(value);
        } else {
            insert_handle(pos, [&] { return make_pinned<T>(value); });
        }
    }

    /// Inserts an independent element moved from `value` at index `pos`.
    ///
    /// Appending at `pos == size()` stays in the current storage mode; inserting
    /// before the end promotes to indirect storage.
    ///
    /// @throws std::out_of_range if `pos > size()`.
    /// @throws std::overflow_error if the resulting size or owner table overflows.
    void insert(std::size_t pos, T&& value) {
        if (pos > size()) { check_index(pos); }
        if (pos == size()) {
            push_back(std::move(value));
        } else {
            insert_handle(pos, [&] { return make_pinned<T>(std::move(value)); });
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
        insert_handle(pos, [&] { return std::move(handle); });
    }

    /// Removes slot `i` and returns its owning handle.
    ///
    /// Promotes storage to indirect mode if needed. Remaining elements keep
    /// their relative order and existing handles remain valid.
    ///
    /// @throws std::out_of_range if `i >= size()`.
    [[nodiscard]] handle_type pop(std::size_t i) {
        check_index(i);
        Promotion pending(*this);
        static_cast<void>(pending.order(size()));
        pending.commit();
        auto handle = existing_handle(i);
        erase_indirect(i);
        return handle;
    }

    /// Removes slot `i` and releases the sequence's ownership of its element.
    ///
    /// Promotes storage to indirect mode if needed. Non-trivial or large
    /// elements are destroyed immediately if no external handle remains; small
    /// trivially destructible elements share a page until its last handle exits.
    ///
    /// @throws std::out_of_range if `i >= size()`.
    void erase(std::size_t i) {
        check_index(i);
        Promotion pending(*this);
        static_cast<void>(pending.order(size()));
        pending.commit();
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
        std::vector<bool> remove;
        remove.reserve(size());
        std::size_t count = 0;
        for (const auto& value : std::as_const(*this)) {
            const bool matched = std::invoke(pred, value);
            remove.push_back(matched);
            count += matched;
        }
        if (count != 0) {
            compact([&](std::size_t i) { return remove[i]; });
        }
        return count;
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

    /// Appends independent copies of all elements in `values`.
    ///
    /// Preserves flat storage when already flat, reuses reserved capacity when
    /// sufficient, and supports spans aliasing this sequence's own flat buffer.
    /// Strong exception safety: if copying or allocation throws, the sequence
    /// keeps its original elements and size.
    ///
    /// @throws std::overflow_error if the resulting size exceeds `PTRDIFF_MAX`.
    void extend(std::span<const T> values) {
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
            for (const auto& value : values) { handles.push_back(make_pinned<T>(value)); }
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
        PyVec     result;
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
            assign_slice(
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
        // Snapshot handles before promoting *this, in case `handles` points into
        // elements inside our flat buffer that promotion will destroy or relocate.
        std::vector<handle_type> stable_handles(handles.begin(), handles.end());
        Promotion                pending(*this);
        assign_slice(
            slice, stable_handles.size(), [&](std::size_t i) { return stable_handles[i]; }, pending
        );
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
    /// Equal elements keep their relative input order. Sorting reorders slots
    /// rather than moving or assigning values, so existing handles stay bound to
    /// the same objects. Inputs with fewer than two elements or already ordered
    /// according to `comp` return without promoting storage.
    ///
    /// Strong exception safety: if `comp` or allocation throws, the sequence's
    /// layout, order, and values remain unchanged.
    template<typename Compare = std::less<T>>
    void sort(Compare comp = {}) {
        if (size() < 2) { return; }
        const auto sort_by = [&](auto value_at) {
            const auto count = size();
            const auto less  = [&](std::size_t a, std::size_t b) {
                return std::invoke(comp, value_at(a), value_at(b));
            };
            std::size_t first_unsorted = 1;
            while (first_unsorted < count && !less(first_unsorted, first_unsorted - 1)) {
                ++first_unsorted;
            }
            if (first_unsorted == count) { return; }
            // Cache value addresses alongside slot IDs so comparisons avoid
            // repeated page or owner lookups, then commit only the new slot order.
            const auto*                          existing = std::get_if<Order>(&storage_);
            std::vector<std::pair<const T*, Id>> candidates;
            candidates.reserve(count);
            for (std::size_t i = 0; i < count; ++i) {
                candidates.emplace_back(
                    std::addressof(value_at(i)), existing ? existing->order()[i] : i << 1
                );
            }
            std::stable_sort(
                candidates.begin(), candidates.end(), [&](const auto& a, const auto& b) {
                    return std::invoke(comp, *a.first, *b.first);
                }
            );
            Promotion pending(*this);
            static_cast<void>(pending.order(count));
            pending.commit();
            auto& slots = indirect().order();
            for (std::size_t i = 0; i < count; ++i) { slots[i] = candidates[i].second; }
        };
        const auto& self = std::as_const(*this);
        if (const auto* values = self.flat()) {
            sort_by([values](std::size_t i) -> const T& { return (*values)[i]; });
        } else if (const auto* pages = self.direct()) {
            sort_by([pages](std::size_t i) -> const T& { return pages->value(i); });
        } else {
            const auto& state = self.indirect();
            sort_by([&state](std::size_t i) -> const T& { return state.value(state.order()[i]); });
        }
    }

    /// Reorders slots according to `indices` so new position `k` holds old slot
    /// `indices[k]`.
    ///
    /// Existing handles remain bound to the same objects. No-op on an empty
    /// sequence.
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
    /// handles.
    ///
    /// Sequences with fewer than two elements return without promoting storage.
    void reverse() {
        if (size() < 2) { return; }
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
    [[nodiscard]] bool operator==(const PyVec& other) const {
        return std::equal(begin(), end(), other.begin(), other.end());
    }
};

}   // namespace pyvec
