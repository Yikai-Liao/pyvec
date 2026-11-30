#include <pyvec/pyvec.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <iterator>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>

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

}   // namespace

TEST_CASE("adopt transfers the vector and deep copies detach aliases") {
    std::vector<int> input{1, 2, 3};
    auto*            address = input.data();
    auto             notes   = PyVec<int>::adopt(std::move(input));
    REQUIRE(notes.is_flat());
    REQUIRE(notes.flat_data() == address);
    notes.extend({notes.flat_data(), notes.size()});
    REQUIRE(notes.is_flat());
    REQUIRE(std::vector<int>(notes.begin(), notes.end()) == std::vector<int>{1, 2, 3, 1, 2, 3});

    auto shared = notes.share(0);
    notes.set_shared(1, shared);
    auto shallow = notes.shallow_copy();
    auto deep    = notes;
    *shared      = 7;
    REQUIRE_FALSE(notes.is_flat());
    REQUIRE(notes.flat_data() == nullptr);
    REQUIRE(shallow.share(0) == shallow.share(1));
    REQUIRE(shallow.share(1) == shared);
    REQUIRE(deep.is_flat());
    REQUIRE(deep[0] == 1);
    REQUIRE(deep[1] == 1);
    deep[0] = 9;
    REQUIRE(deep[1] == 1);
}

TEST_CASE("value and shared iterators are random access") {
    static_assert(std::random_access_iterator<PyVec<int>::iterator>);
    static_assert(std::random_access_iterator<PyVec<int>::const_iterator>);
    static_assert(std::random_access_iterator<PyVec<int>::shared_iterator>);

    auto                       notes = PyVec<int>::adopt({1, 2, 3});
    PyVec<int>::const_iterator first = notes.begin();
    REQUIRE(notes.cend() - first == 3);
    REQUIRE(first[2] == 3);
    REQUIRE(notes.share_end() - notes.share_begin() == 3);
    REQUIRE(notes.share_begin()[1] == notes.share(1));

    auto text = PyVec<std::string>::adopt({"first", "second"});
    REQUIRE(std::make_reverse_iterator(text.cend())->size() == 6);
    std::make_reverse_iterator(text.end())->append("!");
    REQUIRE(text.back() == "second!");
    REQUIRE(std::make_reverse_iterator(text.share_end())->size() == 7);
}

TEST_CASE("shared slices retain touched pages and no unrelated page") {
    auto                     notes     = PyVec<int>::adopt(std::vector<int>(1024, 13));
    const std::weak_ptr<int> untouched = notes.share(900);
    const std::weak_ptr<int> touched   = notes.share(5);
    auto                     slice     = notes.slice_shared({5, 1, 1});
    notes.clear();
    REQUIRE(untouched.expired());
    REQUIRE_FALSE(touched.expired());
    REQUIRE(slice.front() == 13);
    slice.clear();
    REQUIRE(touched.expired());
}

TEST_CASE("shared handles point to live objects after their list releases storage") {
    auto text        = PyVec<std::string>::adopt({"stable string", "another string"});
    auto text_handle = text.share(0);
    REQUIRE(text_handle.get() == std::addressof(text[0]));
    REQUIRE(text_handle->size() == 13);
    text.clear();
    REQUIRE(text_handle->substr(7) == "string");

    std::vector<std::unique_ptr<int>> values;
    for (int i = 0; i < 300; ++i) { values.push_back(std::make_unique<int>(i)); }
    auto move_only   = PyVec<std::unique_ptr<int>>::adopt(std::move(values));
    auto cell_handle = move_only.share(257);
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
    auto appended_handle = appended.share(0);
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
    auto replacement = replaced.share(0);
    REQUIRE(replacement == replaced_child);
    REQUIRE_FALSE(replacement.owner_before(replaced_child));
    REQUIRE_FALSE(replaced_child.owner_before(replacement));
}

TEST_CASE("self insertion and cross-list handles release their owners") {
    std::weak_ptr<int> first;
    std::weak_ptr<int> second;
    {
        auto a = PyVec<int>::adopt({1});
        auto b = PyVec<int>::adopt({2});
        first  = a.share(0);
        second = b.share(0);
        a.push_back_shared(a.share(0));
        b.push_back_shared(a.share(0));
        a.insert_shared(0, b.share(0));
        REQUIRE(a.share(1) == a.share(2));
        REQUIRE(a.share(0) == b.share(0));
        a.clear();
        REQUIRE_FALSE(first.expired());
    }
    REQUIRE(first.expired());
    REQUIRE(second.expired());
}

TEST_CASE("removal releases only the erased owner") {
    auto       notes = PyVec<std::string>::adopt({"first", "second", "third"});
    const auto first = notes.share(0);
    const std::weak_ptr<std::string> second = notes.share(1);
    notes.erase(1);
    REQUIRE(second.expired());
    REQUIRE(notes.pop(0) == first);
    REQUIRE(notes.front() == "third");
    auto                             external = std::make_shared<std::string>("external");
    const std::weak_ptr<std::string> owner    = external;
    notes.push_back_shared(std::move(external));
    notes.erase(1);
    REQUIRE(owner.expired());
    notes.push_back("reused");
    REQUIRE(notes.back() == "reused");
}

TEST_CASE("list operations reorder handles and preserve equal-key order") {
    using Pair        = std::pair<int, int>;
    auto       notes  = PyVec<Pair>::adopt({{2, 0}, {1, 1}, {2, 2}, {1, 3}});
    const auto first  = notes.share(0);
    const auto second = notes.share(1);
    notes.sort([](const Pair& a, const Pair& b) { return a.first < b.first; });
    REQUIRE(notes.share(0) == second);
    REQUIRE(notes.share(2) == first);
    REQUIRE(notes[3].second == 2);
    notes.reverse();
    REQUIRE(notes.share(1) == first);
    notes.permute(std::array<std::size_t, 4>{1, 3, 0, 2});
    REQUIRE(notes.share(0) == first);
    REQUIRE(notes.share(1) == second);
    notes.insert(1, {0, 5});
    REQUIRE(notes[1] == Pair{0, 5});
    REQUIRE(notes.erase_if([](const Pair& v) { return v.first == 1; }) == 2);
    REQUIRE(notes.share(0) == first);
    REQUIRE(
        std::vector<Pair>(notes.begin(), notes.end()) == std::vector<Pair>{{2, 0}, {0, 5}, {2, 2}}
    );
    REQUIRE(second->second == 1);
}

TEST_CASE("slice edits support self alias, reversal and changing length") {
    auto notes = PyVec<int>::adopt({0, 1, 2, 3, 4});
    notes.replace_slice_shared({4, 5, -1}, notes);
    REQUIRE(std::vector<int>(notes.begin(), notes.end()) == std::vector<int>{4, 3, 2, 1, 0});
    notes.extend_shared(notes);
    REQUIRE(notes.size() == 10);
    REQUIRE(notes.share(0) == notes.share(5));
    notes.erase_slice({8, 5, -2});
    REQUIRE(std::vector<int>(notes.begin(), notes.end()) == std::vector<int>{3, 1, 4, 2, 0});
    auto part = notes.slice_shared({1, 2, 2});
    notes.replace_slice_shared({0, 4, 1}, part);
    REQUIRE(std::vector<int>(notes.begin(), notes.end()) == std::vector<int>{1, 2, 0});
    REQUIRE(part.share(0) == notes.share(0));
}

TEST_CASE("invalid arguments leave the original layout and values") {
    auto  notes = PyVec<int>::adopt({2, 1, 3});
    auto* data  = notes.flat_data();
    REQUIRE_THROWS_AS(notes.share(3), std::out_of_range);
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
    REQUIRE_THROWS_AS(source.share(0), std::runtime_error);
    REQUIRE_THROWS_AS(destination.extend_shared(source), std::runtime_error);
    REQUIRE_THROWS_AS(destination.extend({source_data, source.size()}), std::runtime_error);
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
    auto pin  = notes.pop(0);
    REQUIRE(pin == copy.share(0));
    REQUIRE(**pin == 11);
    REQUIRE(notes.empty());
    REQUIRE_FALSE(notes.is_flat());
    auto moved = std::move(copy);
    REQUIRE(copy.empty());
    REQUIRE(pin == moved.share(0));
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
    notes.extend(batch);
    notes.extend({notes.flat_data(), 1});
    REQUIRE(copies == 3);
    REQUIRE(notes.flat_data() == data);
    REQUIRE(notes.back().value == 1);
    const std::array bad_batch{Counted(copies, 4), Counted(copies, 5), Counted(copies, -6)};
    REQUIRE_THROWS_AS(notes.extend(bad_batch), std::runtime_error);
    REQUIRE(copies == 6);
    REQUIRE(notes.flat_data() == data);
    REQUIRE(notes.size() == 4);
    REQUIRE(notes[0].value == 1);
    REQUIRE(notes[1].value == 2);
    REQUIRE(notes[2].value == 3);
    REQUIRE(notes[3].value == 1);
}
