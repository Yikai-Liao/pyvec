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

template<typename T>
struct PinPage {
    struct Slot {
        alignas(T) std::byte bytes[sizeof(T)];
    };

    std::array<Slot, 4096 / sizeof(T)> slots;
    std::size_t                        used = 0;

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

// Construct a stable, mutable object with shared ownership. Small, trivially
// destructible objects share the allocation for a thread-local page. Handles
// may outlive their creating thread and release the page on another thread.
// Other objects are allocated and destroyed individually, as with make_shared.
// Allocation and constructor exceptions propagate to the caller.
template<typename T, typename... Args>
[[nodiscard]] std::shared_ptr<T> make_pinned(Args&&... args) {
    if constexpr (
        std::is_trivially_destructible_v<T> && sizeof(T) <= 64
        && !std::is_const_v<T> && !std::is_volatile_v<T>
    ) {
        auto* current = detail::PinPage<T>::current();
        if (current == nullptr) {
            // A destructor of an earlier thread-local object may call us at thread exit.
            return std::make_shared<T>(std::forward<Args>(args)...);
        }
        if (!*current || (*current)->used == (*current)->slots.size()) {
            *current = std::make_shared_for_overwrite<detail::PinPage<T>>();
        }
        auto page = *current;
        // Claim the slot before calling T, which may construct another pin.
        auto& slot = page->slots[page->used++];
        auto* value
            = std::construct_at(reinterpret_cast<T*>(slot.bytes), std::forward<Args>(args)...);
        return std::shared_ptr<T>(std::move(page), value);
    } else {
        return std::make_shared<T>(std::forward<Args>(args)...);
    }
}

namespace detail {

// Direct slots are owned by pages. Small trivial values live in the page;
// other objects have an independent owner so erasing a slot destroys T as
// soon as its last handle is released, even when a neighbor is still pinned.
template<typename T>
class PagedValues {
public:
    using Handle = std::shared_ptr<T>;
    static constexpr std::size_t page_size
        = sizeof(T) <= 64 ? std::bit_floor(std::min<std::size_t>(256, 4096 / sizeof(T))) : 256;

private:
    static constexpr bool inline_value = std::is_trivially_destructible_v<T> && sizeof(T) <= 64;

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

    // Prepare every allocation and potentially throwing copy before moving any
    // element. Finish relocation before taking handles to the new objects.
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

// Indirect order is one word per slot. Even IDs address the original pages;
// odd IDs index the sequence-owned handle table. An erased table entry stores
// the next free index, so release never allocates and a page owns no aliases.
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
        const auto     additional = count > free_count_ ? count - free_count_ : 0;
        constexpr auto max_owners = no_entry / 2;
        if (additional > max_owners - owners_.size()) {
            throw std::overflow_error("too many shared elements");
        }
        if (const auto required = owners_.size() + additional; required > owners_.capacity()) {
            const auto growth = std::min(max_owners - owners_.capacity(), owners_.capacity() / 2);
            owners_.reserve(std::max(required, owners_.capacity() + growth));
        }
    }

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

// Indexing is already normalized by the caller. An empty slice may start at
// size(); a nonempty slice must visit only valid indices. Step cannot be zero.
struct Slice {
    std::size_t    start = 0;
    std::size_t    count = 0;
    std::ptrdiff_t step  = 1;
};

// Stores independent values until sharing is needed. Borrows and iterators
// expire on structural mutation. Owning handles survive reordering, removal,
// and destruction, and may be released on another thread. Synchronize access
// to a list during mutation and to any element shared across threads.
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

    // Owns unpublished storage until allocations and possibly throwing copies
    // finish. Two lists can stage a change before either commits. Commit
    // only relocates nothrow-movable values and owners.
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

    // All removal operations compact the same order table and release one
    // owner per removed slot. The predicate operates on original indices.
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
        // IDs and owner table entries are fully reserved before either commit.
        std::vector<Id> replaced;
        replaced.reserve(slice.count);
        for (std::size_t i = 0; i < slice.count; ++i) {
            replaced.push_back(original[slice_index(slice, i)]);
        }
        if (other) { other->commit(); }
        destination.commit();
        // The source objects now exist at their stable addresses. Read all
        // handles before changing the order, including for self replacement.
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
    using iterator        = Iterator<false>;
    using const_iterator  = Iterator<true>;
    using shared_iterator = Iterator<false, true>;

    PyVec() = default;
    PyVec(const PyVec& other)
        requires std::is_copy_constructible_v<T>
    {
        auto& values = *flat();
        values.reserve(other.size());
        for (const auto& element : other) { values.emplace_back(element); }
    }
    PyVec(PyVec&& other) noexcept { swap(other); }
    PyVec& operator=(const PyVec& other)
        requires std::is_copy_constructible_v<T>
    {
        if (this != &other) { PyVec(other).swap(*this); }
        return *this;
    }
    PyVec& operator=(PyVec&& other) noexcept {
        if (this != &other) { PyVec(std::move(other)).swap(*this); }
        return *this;
    }

    [[nodiscard]] static PyVec adopt(std::vector<T>&& values) noexcept {
        PyVec result;
        *result.flat() = std::move(values);
        return result;
    }

    [[nodiscard]] std::size_t size() const noexcept {
        if (const auto* values = flat()) { return values->size(); }
        if (const auto* pages = direct()) { return pages->size(); }
        return indirect().order().size();
    }
    [[nodiscard]] bool empty() const noexcept { return size() == 0; }
    void               reserve(std::size_t capacity) {
        if (auto* values = flat()) {
            values->reserve(capacity);
        } else if (auto* pages = direct()) {
            pages->reserve(capacity);
        } else {
            indirect().reserve(capacity);
        }
    }
    void                   swap(PyVec& other) noexcept { storage_.swap(other.storage_); }
    [[nodiscard]] bool     is_flat() const noexcept { return flat() != nullptr; }
    [[nodiscard]] T*       flat_data() noexcept { return is_flat() ? flat()->data() : nullptr; }
    [[nodiscard]] const T* flat_data() const noexcept {
        return is_flat() ? flat()->data() : nullptr;
    }
    [[nodiscard]] T& operator[](std::size_t i) noexcept {
        if (auto* values = flat()) { return (*values)[i]; }
        if (auto* pages = direct()) { return pages->value(i); }
        return indirect().value(indirect().order()[i]);
    }
    [[nodiscard]] const T& operator[](std::size_t i) const noexcept {
        if (const auto* values = flat()) { return (*values)[i]; }
        if (const auto* pages = direct()) { return pages->value(i); }
        return indirect().value(indirect().order()[i]);
    }
    [[nodiscard]] T& at(std::size_t i) {
        check_index(i);
        return (*this)[i];
    }
    [[nodiscard]] const T& at(std::size_t i) const {
        check_index(i);
        return (*this)[i];
    }
    [[nodiscard]] T&       front() { return at(0); }
    [[nodiscard]] const T& front() const { return at(0); }
    [[nodiscard]] T&       back() { return at(size() - 1); }
    [[nodiscard]] const T& back() const { return at(size() - 1); }

    [[nodiscard]] iterator        begin() noexcept { return iterator(this, 0); }
    [[nodiscard]] iterator        end() noexcept { return iterator(this, size()); }
    [[nodiscard]] const_iterator  begin() const noexcept { return cbegin(); }
    [[nodiscard]] const_iterator  end() const noexcept { return cend(); }
    [[nodiscard]] const_iterator  cbegin() const noexcept { return const_iterator(this, 0); }
    [[nodiscard]] const_iterator  cend() const noexcept { return const_iterator(this, size()); }
    [[nodiscard]] shared_iterator share_begin() {
        Promotion pending(*this);
        pending.prepare_sharing();
        pending.commit();
        return shared_iterator(this, 0);
    }
    [[nodiscard]] shared_iterator share_end() {
        static_cast<void>(share_begin());
        return shared_iterator(this, size());
    }

    [[nodiscard]] handle_type share(std::size_t i) {
        check_index(i);
        Promotion pending(*this);
        pending.prepare_sharing();
        pending.commit();
        return existing_handle(i);
    }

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

    void push_back(const T& value) { static_cast<void>(emplace_back(value)); }
    void push_back(T&& value) { static_cast<void>(emplace_back(std::move(value))); }
    template<typename... Args>
    T& emplace_back(Args&&... args) {
        if (auto* values = flat()) { return values->emplace_back(std::forward<Args>(args)...); }
        if (auto* pages = direct()) { return pages->emplace_back(std::forward<Args>(args)...); }
        return insert_handle(size(), [&] { return make_pinned<T>(std::forward<Args>(args)...); });
    }
    void push_back_shared(handle_type handle) { insert_shared(size(), std::move(handle)); }
    void insert(std::size_t pos, const T& value) {
        if (pos > size()) { check_index(pos); }
        if (pos == size()) {
            push_back(value);
        } else {
            insert_handle(pos, [&] { return make_pinned<T>(value); });
        }
    }
    void insert(std::size_t pos, T&& value) {
        if (pos > size()) { check_index(pos); }
        if (pos == size()) {
            push_back(std::move(value));
        } else {
            insert_handle(pos, [&] { return make_pinned<T>(std::move(value)); });
        }
    }
    void insert_shared(std::size_t pos, handle_type handle) {
        if (pos > size()) { check_index(pos); }
        check_handle(handle);
        insert_handle(pos, [&] { return std::move(handle); });
    }
    [[nodiscard]] handle_type pop(std::size_t i) {
        check_index(i);
        Promotion pending(*this);
        static_cast<void>(pending.order(size()));
        pending.commit();
        auto handle = existing_handle(i);
        erase_indirect(i);
        return handle;
    }
    void erase(std::size_t i) {
        check_index(i);
        Promotion pending(*this);
        static_cast<void>(pending.order(size()));
        pending.commit();
        erase_indirect(i);
    }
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
    void clear() noexcept {
        if (auto* values = flat()) {
            values->clear();
        } else if (auto* pages = direct()) {
            *pages = Pages{};
        } else {
            indirect() = Order{};
        }
    }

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
    void extend_shared(PyVec& other) { replace_slice_shared({size(), 0, 1}, other); }
    void extend_shared(std::span<const handle_type> handles) {
        replace_slice_shared({size(), 0, 1}, handles);
    }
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
    void replace_slice_shared(Slice slice, std::span<const handle_type> handles) {
        for (const auto& handle : handles) { check_handle(handle); }
        std::vector<handle_type> stable_handles(handles.begin(), handles.end());
        Promotion                pending(*this);
        assign_slice(
            slice, stable_handles.size(), [&](std::size_t i) { return stable_handles[i]; }, pending
        );
    }
    void erase_slice(Slice slice) {
        check_slice(slice);
        if (slice.count == 0) { return; }
        const auto first = slice.step > 0 ? slice.start : slice_index(slice, slice.count - 1);
        const auto last  = slice.step < 0 ? slice.start : slice_index(slice, slice.count - 1);
        const auto step  = stride(slice);
        compact([&](std::size_t i) { return i >= first && i <= last && (i - first) % step == 0; });
    }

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
            // Cache addresses before sorting. Comparing keys then avoids a
            // page lookup for each comparison. Commit only the slot order.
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
    void reverse() {
        if (size() < 2) { return; }
        Promotion pending(*this);
        static_cast<void>(pending.order(size()));
        pending.commit();
        auto& slots = indirect().order();
        std::reverse(slots.begin(), slots.end());
    }

    [[nodiscard]] PyVec shallow_copy() { return slice_shared({0, size(), 1}); }
    [[nodiscard]] bool  operator==(const PyVec& other) const {
        return std::equal(begin(), end(), other.begin(), other.end());
    }
};

}   // namespace pyvec
