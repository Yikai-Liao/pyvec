#include <pyvec/pyvec.hpp>

#include <cstdint>
#include <memory>
#include <stdexcept>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

namespace {

struct alignas(64) AlignedValue {
    int value;
};

struct TrackedValue {
    int& destroyed;

    explicit TrackedValue(int& counter) : destroyed(counter) {}
    ~TrackedValue() { ++destroyed; }
};

struct ReentrantValue {
    int value;

    explicit ReentrantValue(std::shared_ptr<ReentrantValue>* nested) : value(nested ? 1 : 2) {
        if (nested) {
            *nested = pyvec::make_handle<ReentrantValue>(nullptr);
            throw std::runtime_error("construction failed");
        }
    }
};

}   // namespace

TEST_CASE("handles share allocations across constructor signatures") {
    int  value  = 42;
    auto first  = pyvec::make_handle<int>(value);
    auto second = pyvec::make_handle<int>(7);
    REQUIRE_FALSE(first.owner_before(second));
    REQUIRE_FALSE(second.owner_before(first));
    REQUIRE(first.get() != second.get());
    REQUIRE(*first == 42);
    REQUIRE(*second == 7);
}

TEST_CASE("handles retain aligned objects after page rollover and thread exit") {
    std::vector<std::shared_ptr<AlignedValue>> values;
    std::thread                                producer([&] {
        for (int i = 0; i < 130; ++i) { values.push_back(pyvec::make_handle<AlignedValue>(i)); }
    });
    producer.join();
    REQUIRE_FALSE(values[0].owner_before(values[1]));
    REQUIRE_FALSE(values[1].owner_before(values[0]));
    const bool different_pages
        = values.front().owner_before(values.back()) || values.back().owner_before(values.front());
    REQUIRE(different_pages);
    for (std::size_t i = 0; i < values.size(); ++i) {
        CHECK(reinterpret_cast<std::uintptr_t>(values[i].get()) % alignof(AlignedValue) == 0);
        CHECK(values[i]->value == static_cast<int>(i));
    }
}

TEST_CASE("nontrivial handles destroy only their own object") {
    int  destroyed = 0;
    auto first     = pyvec::make_handle<TrackedValue>(destroyed);
    auto second    = pyvec::make_handle<TrackedValue>(destroyed);
    first.reset();
    REQUIRE(destroyed == 1);
    second.reset();
    REQUIRE(destroyed == 2);
}

TEST_CASE("handles survive nested throwing construction") {
    std::shared_ptr<ReentrantValue> nested;
    REQUIRE_THROWS_AS(pyvec::make_handle<ReentrantValue>(&nested), std::runtime_error);
    REQUIRE(nested);
    auto next = pyvec::make_handle<ReentrantValue>(nullptr);
    REQUIRE(next.get() != nested.get());
    REQUIRE(nested->value == 2);
}

TEST_CASE("handles can be constructed during thread-local teardown") {
    struct LatePin {
        std::shared_ptr<int>* result;

        ~LatePin() { *result = pyvec::make_handle<int>(21); }
    };

    std::shared_ptr<int> result;
    std::thread          producer([&] {
        static thread_local LatePin on_exit{&result};
        auto                        value = pyvec::make_handle<int>(13);
    });
    producer.join();
    REQUIRE(result);
    REQUIRE(*result == 21);
}
