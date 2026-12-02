#include <pyvec/pyvec.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <iterator>
#include <limits>
#include <list>
#include <memory>
#include <ranges>
#include <span>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers.hpp>

using pyvec::PyVec;

namespace {

struct ThrowOnCopy {
    int        value;
    const int* rejected = nullptr;

    explicit ThrowOnCopy(int v, const int* reject = nullptr) : value(v), rejected(reject) {}
    ThrowOnCopy(const ThrowOnCopy& other) : value(other.value), rejected(other.rejected) {
        if (rejected && *rejected == value) { throw std::runtime_error("copy failed"); }
    }
};

template<typename T>
void check_bulk_access(PyVec<T>& values, const std::vector<T>& expected) {
    const auto& view = std::as_const(values);
    auto        out  = expected;
    std::ranges::fill(out, T{});
    view.copy_to(out);
    REQUIRE(out == expected);
    REQUIRE(view.to_vector() == expected);

    std::size_t i = 0;
    view.for_each([&](auto& value) {
        static_assert(std::is_same_v<decltype(value), const T&>);
        REQUIRE(i < expected.size());
        REQUIRE(value == expected[i]);
        REQUIRE(std::addressof(value) == std::addressof(view[i++]));
    });
    REQUIRE(i == expected.size());

    i = 0;
    values.for_each([&](auto& value) {
        static_assert(std::is_same_v<decltype(value), T&>);
        REQUIRE(i < expected.size());
        REQUIRE(std::addressof(value) == std::addressof(values[i++]));
    });
    REQUIRE(i == expected.size());
}

}   // namespace

TEST_CASE("bulk access handles empty and flat storage") {
    PyVec<int> empty;
    check_bulk_access(empty, {});
    std::array<int, 1> extra{};
    REQUIRE_THROWS_WITH(empty.copy_to(extra), "PyVec::copy_to destination size mismatch");

    PyVec<int> values{1, 2, 3};
    check_bulk_access(values, {1, 2, 3});
    REQUIRE_THROWS_AS(values.copy_to({}), std::invalid_argument);
    values.for_each([](int& value) { value *= 2; });
    REQUIRE(values.to_vector() == std::vector<int>{2, 4, 6});
    REQUIRE(values.is_flat());
}

TEST_CASE("bulk access visits inline pages and their partial tail") {
    constexpr auto   page_size = pyvec::detail::PagedValues<int>::page_size;
    std::vector<int> expected(page_size * 2 + 3);
    for (std::size_t i = 0; i < expected.size(); ++i) { expected[i] = static_cast<int>(i + 1); }
    PyVec<int> values{std::vector<int>(expected)};
    const auto handle = values.at_shared(page_size);
    REQUIRE_FALSE(values.is_flat());

    check_bulk_access(values, expected);
    values.for_each([](int& value) { ++value; });
    REQUIRE(*handle == expected[page_size] + 1);
    REQUIRE(values.back() == expected.back() + 1);

    values.clear();
    check_bulk_access(values, {});
}

TEST_CASE("bulk access copies non-inline values in paged and indirect order") {
    constexpr auto           page_size = pyvec::detail::PagedValues<std::string>::page_size;
    std::vector<std::string> expected(page_size + 3);
    for (std::size_t i = 0; i < expected.size(); ++i) { expected[i] = std::to_string(i); }
    PyVec<std::string> values{std::vector<std::string>(expected)};
    const auto         handle = values.at_shared(page_size);
    REQUIRE_FALSE(values.is_flat());

    check_bulk_access(values, expected);
    values.erase(1);
    expected.erase(expected.begin() + 1);
    const auto external = std::make_shared<std::string>("external");
    values.extend_shared(std::array{external});
    expected.push_back(*external);
    check_bulk_access(values, expected);

    values.for_each([](std::string& value) { value += '!'; });
    REQUIRE(*handle == std::to_string(page_size) + '!');
    REQUIRE(*external == "external!");
}

TEST_CASE("bulk access follows edited inline order and preserves shared references") {
    constexpr auto   page_size = pyvec::detail::PagedValues<int>::page_size;
    std::vector<int> expected(page_size * 3 + 5);
    for (std::size_t i = 0; i < expected.size(); ++i) { expected[i] = static_cast<int>(i + 1); }
    PyVec<int> values{std::vector<int>(expected)};
    const auto handle = values.at_shared(page_size + 3);

    values.erase_slice({0, page_size, 1});
    expected.erase(expected.begin(), expected.begin() + page_size);
    values.erase(1);
    expected.erase(expected.begin() + 1);
    values.insert(3, -2);
    expected.insert(expected.begin() + 3, -2);
    const auto replacement = std::make_shared<int>(10'000);
    values.replace_slice_shared({6, 1, 1}, std::array{replacement});
    expected[6] = *replacement;
    values.extend_shared(std::array{std::make_shared<int>(-3), replacement});
    expected.insert(expected.end(), {-3, *replacement});

    check_bulk_access(values, expected);
    values.sort();
    std::ranges::sort(expected);
    check_bulk_access(values, expected);
    values.for_each([](int& value) { ++value; });
    REQUIRE(*handle == static_cast<int>(page_size + 5));
    REQUIRE(*replacement == 10'002);

    values.clear();
    check_bulk_access(values, {});
}

TEST_CASE("vector transfer, initializer_list, flat_span, extract_flat, and deep copies") {
    std::vector<int> input{1, 2, 3};
    auto*            address = input.data();
    PyVec<int>       notes(std::move(input));
    REQUIRE(notes.is_flat());
    REQUIRE(notes.flat_data() == address);
    REQUIRE(notes.flat_span().has_value());
    REQUIRE(notes.flat_span()->data() == address);
    REQUIRE(notes.flat_span()->size() == 3);

    PyVec<int> empty_flat;
    REQUIRE(empty_flat.flat_span().has_value());
    REQUIRE(empty_flat.flat_span()->empty());

    notes.append_range(std::span<const int>{notes.flat_data(), notes.size()});
    REQUIRE(notes.is_flat());
    REQUIRE(std::vector<int>(notes.begin(), notes.end()) == std::vector<int>{1, 2, 3, 1, 2, 3});

    auto shared = notes.at_shared(0);
    notes.set_shared(1, shared);
    auto shallow = notes.shallow_copy();
    auto deep    = notes;
    *shared      = 7;
    REQUIRE_FALSE(notes.is_flat());
    REQUIRE(notes.flat_data() == nullptr);
    REQUIRE_FALSE(notes.flat_span().has_value());
    REQUIRE(shallow.at_shared(0) == shallow.at_shared(1));
    REQUIRE(shallow.at_shared(1) == shared);
    REQUIRE(deep.is_flat());
    REQUIRE(deep[0] == 1);
    REQUIRE(deep[1] == 1);
    deep[0] = 9;
    REQUIRE(deep[1] == 1);

    auto* deep_addr = deep.flat_data();
    auto  extracted = std::move(deep).extract_flat();
    REQUIRE(extracted.has_value());
    REQUIRE(extracted->data() == deep_addr);
    REQUIRE(deep.empty());
    REQUIRE(deep.is_flat());
    REQUIRE_FALSE(std::move(shallow).extract_flat().has_value());
}

TEST_CASE("value and shared iterators, reverse iterators, handles view, and comparisons") {
    static_assert(std::random_access_iterator<PyVec<int>::iterator>);
    static_assert(std::random_access_iterator<PyVec<int>::const_iterator>);
    static_assert(std::random_access_iterator<PyVec<int>::shared_iterator>);
    static_assert(
        std::same_as<PyVec<int>::shared_iterator::iterator_concept, std::random_access_iterator_tag>
    );
    static_assert(
        std::same_as<PyVec<int>::shared_iterator::iterator_category, std::input_iterator_tag>
    );
    static_assert(std::same_as<PyVec<int>::size_type, std::size_t>);
    static_assert(std::same_as<PyVec<int>::difference_type, std::ptrdiff_t>);
    static_assert(std::same_as<PyVec<int>::reference, int&>);
    static_assert(std::same_as<PyVec<int>::const_reference, const int&>);
    static_assert(std::same_as<PyVec<int>::pointer, int*>);
    static_assert(std::same_as<PyVec<int>::const_pointer, const int*>);
    static_assert(pyvec::Slice{0, 2, 1} == pyvec::Slice{0, 2, 1});
    static_assert(pyvec::Slice{0, 2, 1} != pyvec::Slice{0, 2, 2});

    PyVec<int>                 notes{1, 2, 3};
    PyVec<int>::const_iterator first = notes.begin();
    REQUIRE(notes.cend() - first == 3);
    REQUIRE(first[2] == 3);
    REQUIRE(std::vector<int>(notes.rbegin(), notes.rend()) == std::vector<int>{3, 2, 1});
    REQUIRE(std::vector<int>(notes.crbegin(), notes.crend()) == std::vector<int>{3, 2, 1});

    std::vector<int> via_handles;
    for (auto h : notes.handles()) { via_handles.push_back(*h); }
    REQUIRE(via_handles == std::vector<int>{1, 2, 3});
    REQUIRE(notes.share_end() - notes.share_begin() == 3);
    REQUIRE(notes.share_begin()[1] == notes.at_shared(1));

    PyVec<int> larger{1, 2, 4};
    REQUIRE(notes < larger);
    REQUIRE(notes != larger);
    using std::swap;
    swap(notes, larger);
    REQUIRE(notes.back() == 4);
    REQUIRE(larger.back() == 3);

    PyVec<std::string> text{"first", "second"};
    REQUIRE(std::make_reverse_iterator(text.cend())->size() == 6);
    std::make_reverse_iterator(text.end())->append("!");
    REQUIRE(text.back() == "second!");
    REQUIRE(std::make_reverse_iterator(text.share_end())->size() == 7);
}

TEST_CASE("shared slices retain touched pages and no unrelated page") {
    PyVec<int>               notes(std::vector<int>(1024, 13));
    const std::weak_ptr<int> untouched = notes.at_shared(900);
    const std::weak_ptr<int> touched   = notes.at_shared(5);
    auto                     slice     = notes.slice_shared({5, 1, 1});
    notes.clear();
    REQUIRE(untouched.expired());
    REQUIRE_FALSE(touched.expired());
    REQUIRE(slice.front() == 13);
    slice.clear();
    REQUIRE(touched.expired());
}

TEST_CASE("page-aligned shared slices isolate subsequent appends on both sides") {
    PyVec<int> notes(std::vector<int>(300, 1));
    for (int i = 0; i < 300; ++i) { notes[static_cast<std::size_t>(i)] = i; }
    auto half = notes.slice_shared({0, 100, 1});
    auto copy = notes.shallow_copy();
    REQUIRE(half.at_shared(42) == notes.at_shared(42));
    REQUIRE(copy.at_shared(299) == notes.at_shared(299));

    half.push_back(9001);
    copy.push_back(9002);
    notes.push_back(9003);
    REQUIRE(notes[100] == 100);
    REQUIRE(notes.back() == 9003);
    REQUIRE(half.back() == 9001);
    REQUIRE(copy.back() == 9002);
    REQUIRE(copy[299] == 299);
}

TEST_CASE("shared handles point to live objects after their list releases storage") {
    PyVec<std::string> text{"stable string", "another string"};
    auto               text_handle = text.at_shared(0);
    REQUIRE(text_handle.get() == std::addressof(text[0]));
    REQUIRE(text_handle->size() == 13);
    text.clear();
    REQUIRE(text_handle->substr(7) == "string");

    std::vector<std::unique_ptr<int>> values;
    for (int i = 0; i < 300; ++i) { values.push_back(std::make_unique<int>(i)); }
    PyVec<std::unique_ptr<int>> move_only(std::move(values));
    auto                        cell_handle = move_only.at_shared(257);
    REQUIRE(cell_handle.get() == std::addressof(move_only[257]));
    move_only.clear();
    REQUIRE(**cell_handle == 257);
}

TEST_CASE("shared span edits retain handles into flat elements") {
    struct Node {
        int                   value;
        std::shared_ptr<Node> child;
    };

    std::weak_ptr<Node> append_owner;
    PyVec<Node>         appended;
    {
        auto child   = std::make_shared<Node>(Node{7, {}});
        append_owner = child;
        appended.push_back(Node{1, child});
        std::span<const PyVec<Node>::handle_type> handles(&appended[0].child, 1);
        appended.extend_shared(handles);
    }
    REQUIRE(appended.size() == 2);
    REQUIRE(appended[0].value == 1);
    appended.erase(0);
    auto appended_child = append_owner.lock();
    REQUIRE(appended_child);
    auto appended_handle = appended.at_shared(0);
    REQUIRE(appended_handle == appended_child);
    REQUIRE_FALSE(appended_handle.owner_before(appended_child));
    REQUIRE_FALSE(appended_child.owner_before(appended_handle));

    std::weak_ptr<Node> replace_owner;
    PyVec<Node>         replaced;
    {
        auto child    = std::make_shared<Node>(Node{11, {}});
        replace_owner = child;
        replaced.push_back(Node{2, child});
        std::span<const PyVec<Node>::handle_type> handles(&replaced[0].child, 1);
        replaced.replace_slice_shared({0, 1, 1}, handles);
    }
    REQUIRE(replaced.size() == 1);
    auto replaced_child = replace_owner.lock();
    REQUIRE(replaced_child);
    auto replacement = replaced.at_shared(0);
    REQUIRE(replacement == replaced_child);
    REQUIRE_FALSE(replacement.owner_before(replaced_child));
    REQUIRE_FALSE(replaced_child.owner_before(replacement));
}

TEST_CASE("self insertion and cross-list handles release their owners") {
    std::weak_ptr<int> first;
    std::weak_ptr<int> second;
    {
        PyVec<int> a{1};
        PyVec<int> b{2};
        first  = a.at_shared(0);
        second = b.at_shared(0);
        a.push_back_shared(a.at_shared(0));
        b.push_back_shared(a.at_shared(0));
        a.insert_shared(0, b.at_shared(0));
        REQUIRE(a.at_shared(1) == a.at_shared(2));
        REQUIRE(a.at_shared(0) == b.at_shared(0));
        a.clear();
        REQUIRE_FALSE(first.expired());
    }
    REQUIRE(first.expired());
    REQUIRE(second.expired());
}

TEST_CASE("removal releases only the erased owner and pop_back stays flat") {
    PyVec<int> flat_vals{10, 20, 30};
    flat_vals.pop_back();
    REQUIRE(flat_vals.is_flat());
    REQUIRE(flat_vals == PyVec<int>{10, 20});

    PyVec<std::string>               notes{"first", "second", "third"};
    const auto                       first  = notes.at_shared(0);
    const std::weak_ptr<std::string> second = notes.at_shared(1);
    notes.erase(1);
    REQUIRE(second.expired());
    REQUIRE(notes.pop_shared(0) == first);
    REQUIRE(notes.front() == "third");
    auto                             external = std::make_shared<std::string>("external");
    const std::weak_ptr<std::string> owner    = external;
    notes.push_back_shared(std::move(external));
    notes.pop_back();
    REQUIRE(owner.expired());
    notes.push_back("reused");
    REQUIRE(notes.back() == "reused");
}

TEST_CASE("list operations reorder handles and preserve equal-key order") {
    using Pair = std::pair<int, int>;
    PyVec<Pair> notes{{2, 0}, {1, 1}, {2, 2}, {1, 3}};
    const auto  first  = notes.at_shared(0);
    const auto  second = notes.at_shared(1);
    notes.sort([](const Pair& a, const Pair& b) { return a.first < b.first; });
    REQUIRE(notes.at_shared(0) == second);
    REQUIRE(notes.at_shared(2) == first);
    REQUIRE(notes[3].second == 2);
    notes.reverse();
    REQUIRE(notes.at_shared(1) == first);
    notes.permute(std::array<std::size_t, 4>{1, 3, 0, 2});
    REQUIRE(notes.at_shared(0) == first);
    REQUIRE(notes.at_shared(1) == second);
    notes.insert(1, {0, 5});
    REQUIRE(notes[1] == Pair{0, 5});
    REQUIRE(pyvec::erase_if(notes, [](const Pair& v) { return v.first == 1; }) == 2);
    REQUIRE(notes.at_shared(0) == first);
    REQUIRE(
        std::vector<Pair>(notes.begin(), notes.end()) == std::vector<Pair>{{2, 0}, {0, 5}, {2, 2}}
    );
    REQUIRE(second->second == 1);
}

TEST_CASE("flat sort stays flat and preserves equal-key order") {
    using Pair = std::pair<int, int>;
    PyVec<Pair> values{{2, 0}, {1, 1}, {2, 2}, {1, 3}};

    values.sort([](const Pair& a, const Pair& b) { return a.first < b.first; });

    REQUIRE(values.is_flat());
    REQUIRE(
        std::vector<Pair>(values.begin(), values.end())
        == std::vector<Pair>{{1, 1}, {1, 3}, {2, 0}, {2, 2}}
    );
}

TEST_CASE("flat reverse and permute stay flat") {
    PyVec<int> values{1, 2, 3, 4};

    values.reverse();
    REQUIRE(values.is_flat());
    REQUIRE(std::vector<int>(values.begin(), values.end()) == std::vector<int>{4, 3, 2, 1});

    const std::vector<std::size_t> order{2, 0, 3, 1};
    values.permute(order);
    REQUIRE(values.is_flat());
    REQUIRE(std::vector<int>(values.begin(), values.end()) == std::vector<int>{2, 4, 1, 3});
}

TEST_CASE("flat value edits stay flat") {
    PyVec<int> values{1, 2, 3, 4, 5, 6};
    const auto contents = [&] { return std::vector<int>(values.begin(), values.end()); };

    values.insert(1, 9);
    REQUIRE(values.is_flat());
    REQUIRE(contents() == std::vector<int>{1, 9, 2, 3, 4, 5, 6});

    values.erase(0);
    REQUIRE(values.is_flat());
    REQUIRE(contents() == std::vector<int>{9, 2, 3, 4, 5, 6});

    REQUIRE(values.erase_if([](int v) { return v % 2 == 0; }) == 3);
    REQUIRE(values.is_flat());
    REQUIRE(contents() == std::vector<int>{9, 3, 5});

    values.erase_slice(pyvec::Slice{2, 2, -2});
    REQUIRE(values.is_flat());
    REQUIRE(contents() == std::vector<int>{3});

    auto popped = values.pop_shared(0);
    REQUIRE(*popped == 3);
    REQUIRE(values.is_flat());
    REQUIRE(values.empty());
}

TEST_CASE("throwing copies leave flat value edits unchanged") {
    int        reject   = 0;
    const auto contents = [](const PyVec<ThrowOnCopy>& values) {
        std::vector<int> out;
        for (const auto& value : values) { out.push_back(value.value); }
        return out;
    };
    PyVec<ThrowOnCopy> values;
    for (int v : {1, 2, 3}) { values.emplace_back(v, &reject); }
    reject = 2;

    REQUIRE_THROWS_AS(values.insert(0, ThrowOnCopy{4}), std::runtime_error);
    REQUIRE_THROWS_AS(values.erase(0), std::runtime_error);
    REQUIRE_THROWS_AS(values.pop_shared(0), std::runtime_error);
    REQUIRE_THROWS_AS(values.reverse(), std::runtime_error);
    REQUIRE(values.is_flat());
    REQUIRE(contents(values) == std::vector<int>{1, 2, 3});

    values.erase(1);
    REQUIRE(values.is_flat());
    REQUIRE(contents(values) == std::vector<int>{1, 3});
}

TEST_CASE("try_flatten keeps the flat buffer", "[try_flatten]") {
    PyVec<int>  values{1, 2, 3};
    const auto* address = values.flat_data();
    REQUIRE(values.try_flatten());
    REQUIRE(values.is_flat());
    REQUIRE(values.flat_data() == address);
    REQUIRE(std::vector<int>(values.begin(), values.end()) == std::vector<int>{1, 2, 3});
}

TEST_CASE("try_flatten waits for handles to paged values", "[try_flatten]") {
    const auto check = []<typename T>(std::initializer_list<T> input) {
        PyVec<T>    values(input);
        auto        handle  = values.at_shared(1);
        const auto* address = handle.get();
        REQUIRE_FALSE(values.try_flatten());
        REQUIRE_FALSE(values.is_flat());
        REQUIRE(&values[1] == address);
        REQUIRE(handle.get() == address);
        REQUIRE(std::ranges::equal(values, input));

        handle.reset();
        REQUIRE(values.try_flatten());
        REQUIRE(values.is_flat());
        REQUIRE(std::ranges::equal(values, input));
    };
    check({1, 2, 3});
    check({std::string("one"), std::string("two"), std::string("three")});
}

TEST_CASE("try_flatten waits for handles to edited values", "[try_flatten]") {
    const auto check = []<typename T>(T first, T erased, T last, T inserted) {
        PyVec<T>    values{first, erased, last};
        auto        handle  = values.at_shared(2);
        const auto* address = handle.get();
        values.erase(1);
        values.insert(1, inserted);
        const auto expected = std::array{first, inserted, last};

        REQUIRE_FALSE(values.try_flatten());
        REQUIRE_FALSE(values.is_flat());
        REQUIRE(&values[2] == address);
        REQUIRE(handle.get() == address);
        REQUIRE(std::ranges::equal(values, expected));

        handle.reset();
        REQUIRE(values.try_flatten());
        REQUIRE(values.is_flat());
        REQUIRE(std::ranges::equal(values, expected));
    };
    check(1, 2, 3, 4);
    check(std::string("one"), std::string("two"), std::string("three"), std::string("four"));
}

TEST_CASE("try_flatten follows logical order past released pages", "[try_flatten]") {
    const auto page_size = pyvec::detail::PagedValues<int>::page_size;
    PyVec<int> values{std::vector<int>(page_size + 3, 0)};
    values[page_size]     = 1;
    values[page_size + 1] = 2;
    values[page_size + 2] = 3;
    static_cast<void>(values.at_shared(0));
    values.erase_slice({0, page_size, 1});
    values.reverse();
    REQUIRE(values.try_flatten());
    REQUIRE(values.is_flat());
    REQUIRE(std::vector<int>(values.begin(), values.end()) == std::vector<int>{3, 2, 1});
}

TEST_CASE("try_flatten waits for shared sequences", "[try_flatten]") {
    PyVec<int> values{1, 2, 3};
    {
        PyVec<int> other;
        SECTION("page-aligned shallow copy") { other = values.shallow_copy(); }
        SECTION("unaligned slice") { other = values.slice_shared({1, 2, 1}); }
        REQUIRE_FALSE(values.try_flatten());
        REQUIRE_FALSE(other.try_flatten());
        REQUIRE_FALSE(values.is_flat());
        REQUIRE_FALSE(other.is_flat());
    }
    REQUIRE(values.try_flatten());
    REQUIRE(values.is_flat());
    REQUIRE(std::vector<int>(values.begin(), values.end()) == std::vector<int>{1, 2, 3});
}

TEST_CASE("try_flatten groups a page with handles to its removed slots", "[try_flatten]") {
    PyVec<int> values{1, 2, 3};
    auto       handle = values.at_shared(0);
    values.erase(0);
    values.push_back_shared(std::move(handle));
    REQUIRE(values.try_flatten());
    REQUIRE(values.is_flat());
    REQUIRE(std::vector<int>(values.begin(), values.end()) == std::vector<int>{2, 3, 1});
}

TEST_CASE("try_flatten refuses multiple slots for the same value", "[try_flatten]") {
    PyVec<int> values{1, 2, 3};
    SECTION("page slot and shared owner") { values.set_shared(1, values.at_shared(0)); }
    SECTION("two owners of one object") {
        values.set_shared(0, std::make_shared<int>(1));
        values.set_shared(1, values.at_shared(0));
    }
    SECTION("page slot and appended shared owner") {
        values.push_back_shared(values.at_shared(0));
        values.erase_slice({1, 2, 1});
        values.push_back_shared(std::make_shared<int>(3));
    }
    SECTION("shared self-replacement") {
        values.replace_slice_shared({1, 2, 1}, values);
        values.erase(2);
    }
    REQUIRE_FALSE(values.try_flatten());
    REQUIRE_FALSE(values.is_flat());
    REQUIRE(&values[0] == &values[1]);
    REQUIRE(std::vector<int>(values.begin(), values.end()) == std::vector<int>{1, 1, 3});
    values.erase(1);
    REQUIRE(values.try_flatten());
    REQUIRE(values.is_flat());
    REQUIRE(std::vector<int>(values.begin(), values.end()) == std::vector<int>{1, 3});
}

TEST_CASE("try_flatten accounts for the current pin page", "[try_flatten]") {
    struct Note {
        int time;
    };

    PyVec<Note> values;
    values.push_back_shared(pyvec::make_handle<Note>(1));
    values.push_back_shared(pyvec::make_handle<Note>(2));
    const auto* address = &values[1];
    SECTION("an external handle keeps the page shared") {
        auto handle = values.at_shared(1);
        REQUIRE_FALSE(values.try_flatten());
        REQUIRE_FALSE(values.is_flat());
        REQUIRE(&values[1] == address);
        REQUIRE(handle.get() == address);
        REQUIRE(values[0].time == 1);
        REQUIRE(values[1].time == 2);
    }
    SECTION("another sequence keeps the page shared through a different slot") {
        PyVec<Note> other;
        other.push_back_shared(pyvec::make_handle<Note>(3));
        REQUIRE_FALSE(values.try_flatten());
        REQUIRE_FALSE(other.try_flatten());
        REQUIRE_FALSE(values.is_flat());
        REQUIRE(&values[1] == address);
    }
    REQUIRE(values.try_flatten());
    REQUIRE(values.is_flat());
    REQUIRE(values[0].time == 1);
    REQUIRE(values[1].time == 2);
}

TEST_CASE("throwing copies leave try_flatten storage unchanged", "[try_flatten]") {
    int                reject = 0;
    PyVec<ThrowOnCopy> values;
    for (int v : {1, 2, 3}) { values.emplace_back(v, &reject); }
    static_cast<void>(values.at_shared(0));
    SECTION("paged") {}
    SECTION("indirect") { values.reverse(); }
    const auto* address  = &values[0];
    const auto  contents = [&] {
        std::vector<int> out;
        for (const auto& value : values) { out.push_back(value.value); }
        return out;
    };
    const auto expected = contents();
    reject              = 2;
    REQUIRE_THROWS_AS(values.try_flatten(), std::runtime_error);
    REQUIRE_FALSE(values.is_flat());
    REQUIRE(&values[0] == address);
    REQUIRE(contents() == expected);
}

TEST_CASE("throwing flat sort leaves values and storage unchanged") {
    PyVec<int> values{3, 1, 2};
    const auto before = std::vector<int>(values.begin(), values.end());

    REQUIRE_THROWS_AS(
        values.sort([](int, int) -> bool { throw std::runtime_error("compare failed"); }),
        std::runtime_error
    );
    REQUIRE(values.is_flat());
    REQUIRE(std::vector<int>(values.begin(), values.end()) == before);
}

TEST_CASE("sort preserves handles for small trivially copyable move-only values") {
    struct MoveOnly {
        int value;

        explicit MoveOnly(int v) : value(v) {}
        MoveOnly(const MoveOnly&) = delete;
        MoveOnly(MoveOnly&&)      = default;
    };
    static_assert(std::is_trivially_copyable_v<MoveOnly>);
    static_assert(!std::is_copy_constructible_v<MoveOnly>);
    static_assert(sizeof(MoveOnly) <= 12 && alignof(MoveOnly) <= 4);

    PyVec<MoveOnly> values;
    values.emplace_back(2);
    values.emplace_back(1);
    values.emplace_back(2);
    const auto first  = values.at_shared(0);
    const auto second = values.at_shared(1);
    const auto third  = values.at_shared(2);

    values.sort([](const MoveOnly& a, const MoveOnly& b) { return a.value < b.value; });

    REQUIRE(values[0].value == 1);
    REQUIRE(values[1].value == 2);
    REQUIRE(values[2].value == 2);
    REQUIRE(values.at_shared(0) == second);
    REQUIRE(values.at_shared(1) == first);
    REQUIRE(values.at_shared(2) == third);
}

TEST_CASE("append_range accepts non-contiguous input ranges") {
    PyVec<int>     vals{1, 2};
    std::list<int> extra{3, 4, 5};
    vals.append_range(extra | std::views::transform([](int x) { return x * 10; }));
    REQUIRE(vals.is_flat());
    REQUIRE(vals == PyVec<int>{1, 2, 30, 40, 50});

    auto pin = vals.at_shared(0);
    vals.append_range(extra);
    REQUIRE(*pin == 1);
    REQUIRE(vals == PyVec<int>{1, 2, 30, 40, 50, 3, 4, 5});
}

TEST_CASE("slice edits support self alias, reversal and changing length") {
    PyVec<int> notes{0, 1, 2, 3, 4};
    notes.replace_slice_shared({4, 5, -1}, notes);
    REQUIRE(std::vector<int>(notes.begin(), notes.end()) == std::vector<int>{4, 3, 2, 1, 0});
    notes.extend_shared(notes);
    REQUIRE(notes.size() == 10);
    REQUIRE(notes.at_shared(0) == notes.at_shared(5));
    notes.erase_slice({8, 5, -2});
    REQUIRE(std::vector<int>(notes.begin(), notes.end()) == std::vector<int>{3, 1, 4, 2, 0});
    auto part = notes.slice_shared({1, 2, 2});
    notes.replace_slice_shared({0, 4, 1}, part);
    REQUIRE(std::vector<int>(notes.begin(), notes.end()) == std::vector<int>{1, 2, 0});
    REQUIRE(part.at_shared(0) == notes.at_shared(0));
}

TEST_CASE("invalid arguments leave the original layout and values") {
    PyVec<int> notes{2, 1, 3};
    auto*      data = notes.flat_data();
    REQUIRE_THROWS_AS(notes.at_shared(3), std::out_of_range);
    REQUIRE_THROWS_AS(notes.insert(4, 0), std::out_of_range);
    REQUIRE_THROWS_AS(notes.push_back_shared(nullptr), std::invalid_argument);
    REQUIRE_THROWS_AS(notes.erase_slice({0, 1, 0}), std::invalid_argument);
    REQUIRE_THROWS_AS(
        notes.erase_slice({1, 2, std::numeric_limits<std::ptrdiff_t>::min()}), std::out_of_range
    );
    REQUIRE_THROWS_AS(notes.replace_slice_shared({0, 2, 2}, notes), std::invalid_argument);
    REQUIRE_THROWS_AS(notes.permute(std::array<std::size_t, 3>{0, 0, 1}), std::invalid_argument);
    REQUIRE_THROWS_AS(
        notes.sort([](int, int) -> bool { throw std::runtime_error("compare failed"); }),
        std::runtime_error
    );
    REQUIRE_THROWS_AS(
        notes.erase_if([](int) -> bool { throw std::runtime_error("predicate failed"); }),
        std::runtime_error
    );
    REQUIRE(notes.flat_data() == data);
    REQUIRE(notes.front() == 2);
}

TEST_CASE("failed relocation or copy does not publish a partial operation") {
    int                reject = 0;
    PyVec<ThrowOnCopy> source;
    source.emplace_back(1, &reject);
    source.emplace_back(2, &reject);
    PyVec<ThrowOnCopy> destination;
    destination.emplace_back(3, &reject);
    const auto* source_data      = source.flat_data();
    const auto* destination_data = destination.flat_data();
    reject                       = 2;
    REQUIRE_THROWS_AS(source.at_shared(0), std::runtime_error);
    REQUIRE_THROWS_AS(destination.extend_shared(source), std::runtime_error);
    REQUIRE_THROWS_AS(
        destination.append_range(std::span<const ThrowOnCopy>{source_data, source.size()}),
        std::runtime_error
    );
    REQUIRE(source.flat_data() == source_data);
    REQUIRE(destination.flat_data() == destination_data);
    REQUIRE(source.size() == 2);
    REQUIRE(destination.size() == 1);
    REQUIRE(source[1].value == 2);
    REQUIRE(destination[0].value == 3);
}

TEST_CASE("nothrow-movable values keep identity across mode upgrades") {
    auto notes = PyVec<std::unique_ptr<int>>{};
    notes.push_back(std::make_unique<int>(11));
    auto copy = notes.shallow_copy();
    auto pin  = notes.pop_shared(0);
    REQUIRE(pin == copy.at_shared(0));
    REQUIRE(**pin == 11);
    REQUIRE(notes.empty());
    REQUIRE_FALSE(notes.is_flat());
    auto moved = std::move(copy);
    REQUIRE(copy.empty());
    REQUIRE(pin == moved.at_shared(0));
}

TEST_CASE("flat extension reuses reserved storage for throwing copies") {
    struct Counted {
        int* copies;
        int  value;

        Counted(int& count, int id) : copies(&count), value(id) {}
        Counted(const Counted& other) : copies(other.copies), value(other.value) {
            ++*copies;
            if (value < 0) { throw std::runtime_error("copy failed"); }
        }
    };

    int            copies = 0;
    PyVec<Counted> notes;
    notes.reserve(8);
    notes.emplace_back(copies, 1);
    auto*            data = notes.flat_data();
    const std::array batch{Counted(copies, 2), Counted(copies, 3)};
    notes.append_range(batch);
    notes.append_range(std::span<const Counted>{notes.flat_data(), 1});
    REQUIRE(copies == 3);
    REQUIRE(notes.flat_data() == data);
    REQUIRE(notes.back().value == 1);
    const std::array bad_batch{Counted(copies, 4), Counted(copies, 5), Counted(copies, -6)};
    REQUIRE_THROWS_AS(notes.append_range(bad_batch), std::runtime_error);
    REQUIRE(copies == 6);
    REQUIRE(notes.flat_data() == data);
    REQUIRE(notes.size() == 4);
    REQUIRE(notes[0].value == 1);
    REQUIRE(notes[1].value == 2);
    REQUIRE(notes[2].value == 3);
    REQUIRE(notes[3].value == 1);
}

namespace {

struct EagerDirect {
    static inline int default_ctors = 0;

    int value = 7;

    EagerDirect() noexcept { ++default_ctors; }
    explicit EagerDirect(int v) : value(v) {
        if (v < 0) { throw std::runtime_error("negative value"); }
    }
};

}   // namespace

TEST_CASE("Direct-array pages eagerly default-construct slots and leave failed appends alone") {
    static_assert(std::is_trivially_copyable_v<EagerDirect>);
    static_assert(std::is_nothrow_default_constructible_v<EagerDirect>);
    static_assert(pyvec::detail::PagedValues<EagerDirect>::is_direct_array);

    constexpr auto page_size   = pyvec::detail::PagedValues<EagerDirect>::page_size;
    EagerDirect::default_ctors = 0;

    PyVec<EagerDirect> values;
    values.emplace_back(10);
    REQUIRE(EagerDirect::default_ctors == 0);

    // Promoting to paged allocates one std::array<EagerDirect, page_size>.
    auto pinned = values.at_shared(0);
    REQUIRE(pinned->value == 10);
    REQUIRE(EagerDirect::default_ctors == static_cast<int>(page_size));

    // A throwing emplace_back leaves the trivially-copyable slot alone without calling T() again.
    REQUIRE_THROWS_AS(values.emplace_back(-1), std::runtime_error);
    REQUIRE(values.size() == 1);
    REQUIRE(EagerDirect::default_ctors == static_cast<int>(page_size));

    // Subsequent valid append still succeeds in the same slot.
    values.emplace_back(20);
    REQUIRE(values.size() == 2);
    REQUIRE(values[0].value == 10);
    REQUIRE(values[1].value == 20);
    REQUIRE(EagerDirect::default_ctors == static_cast<int>(page_size));
}

TEST_CASE("copy_to copies reordered external shared handles into a non-overlapping destination") {
    auto owner = std::make_shared<std::array<int, 2>>(std::array<int, 2>{1, 2});
    auto h0    = std::shared_ptr<int>(owner, &(*owner)[0]);
    auto h1    = std::shared_ptr<int>(owner, &(*owner)[1]);

    PyVec<int> values;
    values.push_back_shared(h1);
    values.push_back_shared(h0);

    std::array<int, 2> dst{0, 0};
    values.copy_to(dst);
    REQUIRE(dst == std::array<int, 2>{2, 1});
}
