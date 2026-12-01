// SPDX-License-Identifier: MIT

#include <pyvec/pyvec.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <memory>
#include <new>
#include <random>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include <benchmark/benchmark.h>

#if defined(PYVEC_BENCH_TRACK_MEMORY)

namespace {

struct AllocHeader {
    void*         raw_base;
    std::size_t   size;
    std::uint64_t epoch;
};

struct MemoryStats {
    std::uint64_t epoch           = 0;   // 0 = inactive; >0 = active MemoryScope epoch
    std::uint64_t next_epoch      = 1;
    std::int64_t  live_bytes      = 0;
    std::int64_t  peak_bytes      = 0;
    std::int64_t  alloc_bytes     = 0;
    std::int64_t  alloc_count     = 0;
    std::int64_t  retained_bytes  = 0;
    std::int64_t  retained_allocs = 0;
    std::int64_t  live_allocs     = 0;
};

[[nodiscard]] MemoryStats& memory_stats() noexcept {
    static thread_local MemoryStats stats;
    return stats;
}

[[nodiscard]] void* tracked_alloc(std::size_t size, std::size_t alignment) {
    const std::size_t eff_align = std::max(alignment, alignof(std::max_align_t));
    const std::size_t request   = size == 0 ? 1 : size;
    const std::size_t total     = request + eff_align + sizeof(AllocHeader);
    void*             raw       = std::malloc(total);   // NOLINT(cppcoreguidelines-owning-memory)
    if (raw == nullptr) { return nullptr; }

    auto&      stats     = memory_stats();
    const auto raw_addr  = reinterpret_cast<std::uintptr_t>(raw);
    const auto user_addr = (raw_addr + sizeof(AllocHeader) + eff_align - 1) & ~(eff_align - 1);
    auto*      header    = reinterpret_cast<AllocHeader*>(user_addr - sizeof(AllocHeader));
    header->raw_base     = raw;
    header->size         = request;
    header->epoch        = stats.epoch;

    if (stats.epoch != 0) {
        stats.live_bytes += static_cast<std::int64_t>(request);
        stats.alloc_bytes += static_cast<std::int64_t>(request);
        ++stats.alloc_count;
        ++stats.live_allocs;
        if (stats.live_bytes > stats.peak_bytes) { stats.peak_bytes = stats.live_bytes; }
    }
    return reinterpret_cast<void*>(user_addr);
}

void tracked_free(void* ptr) noexcept {
    if (ptr == nullptr) { return; }
    const auto  user_addr = reinterpret_cast<std::uintptr_t>(ptr);
    const auto* header    = reinterpret_cast<const AllocHeader*>(user_addr - sizeof(AllocHeader));
    const auto  size      = header->size;
    const auto  epoch     = header->epoch;
    void*       raw       = header->raw_base;

    auto& stats = memory_stats();
    // Only deduct frees of blocks allocated inside this MemoryScope epoch so releasing
    // an untracked setup buffer never cancels out newly retained storage.
    if (stats.epoch != 0 && epoch == stats.epoch) {
        stats.live_bytes -= static_cast<std::int64_t>(size);
        --stats.live_allocs;
    }
    std::free(raw);   // NOLINT(cppcoreguidelines-owning-memory)
}

}   // namespace

void* operator new(std::size_t size) {
    if (void* ptr = tracked_alloc(size, alignof(std::max_align_t))) { return ptr; }
    throw std::bad_alloc();
}
void* operator new[](std::size_t size) {
    if (void* ptr = tracked_alloc(size, alignof(std::max_align_t))) { return ptr; }
    throw std::bad_alloc();
}
void* operator new(std::size_t size, const std::nothrow_t&) noexcept {
    return tracked_alloc(size, alignof(std::max_align_t));
}
void* operator new[](std::size_t size, const std::nothrow_t&) noexcept {
    return tracked_alloc(size, alignof(std::max_align_t));
}
void* operator new(std::size_t size, std::align_val_t align) {
    if (void* ptr = tracked_alloc(size, static_cast<std::size_t>(align))) { return ptr; }
    throw std::bad_alloc();
}
void* operator new[](std::size_t size, std::align_val_t align) {
    if (void* ptr = tracked_alloc(size, static_cast<std::size_t>(align))) { return ptr; }
    throw std::bad_alloc();
}
void* operator new(std::size_t size, std::align_val_t align, const std::nothrow_t&) noexcept {
    return tracked_alloc(size, static_cast<std::size_t>(align));
}
void* operator new[](std::size_t size, std::align_val_t align, const std::nothrow_t&) noexcept {
    return tracked_alloc(size, static_cast<std::size_t>(align));
}

void operator delete(void* ptr) noexcept { tracked_free(ptr); }
void operator delete[](void* ptr) noexcept { tracked_free(ptr); }
void operator delete(void* ptr, std::size_t) noexcept { tracked_free(ptr); }
void operator delete[](void* ptr, std::size_t) noexcept { tracked_free(ptr); }
void operator delete(void* ptr, const std::nothrow_t&) noexcept { tracked_free(ptr); }
void operator delete[](void* ptr, const std::nothrow_t&) noexcept { tracked_free(ptr); }
void operator delete(void* ptr, std::align_val_t) noexcept { tracked_free(ptr); }
void operator delete[](void* ptr, std::align_val_t) noexcept { tracked_free(ptr); }
void operator delete(void* ptr, std::size_t, std::align_val_t) noexcept { tracked_free(ptr); }
void operator delete[](void* ptr, std::size_t, std::align_val_t) noexcept { tracked_free(ptr); }
void operator delete(void* ptr, std::align_val_t, const std::nothrow_t&) noexcept {
    tracked_free(ptr);
}
void operator delete[](void* ptr, std::align_val_t, const std::nothrow_t&) noexcept {
    tracked_free(ptr);
}

#endif

namespace pyvec_compat {
template<typename T>
void make_handle(...) = delete;
template<typename T>
void make_pinned(...) = delete;
}   // namespace pyvec_compat

namespace {
class MemoryScope {
public:
    explicit MemoryScope(benchmark::State& state, std::size_t elem_count) noexcept :
        state_(state), elem_count_(elem_count) {
#if defined(PYVEC_BENCH_TRACK_MEMORY)
        benchmark::ClobberMemory();
        auto&      stats = memory_stats();
        const auto next  = stats.next_epoch++;
        stats            = MemoryStats{};
        stats.next_epoch = next + 1;
        stats.epoch      = next;
        benchmark::ClobberMemory();
#else
        (void)state_;
        (void)elem_count_;
#endif
    }

    void publish() {
#if defined(PYVEC_BENCH_TRACK_MEMORY)
        benchmark::ClobberMemory();
        auto& stats                        = memory_stats();
        stats.epoch                        = 0;
        stats.retained_bytes               = std::max<std::int64_t>(0, stats.live_bytes);
        stats.retained_allocs              = std::max<std::int64_t>(0, stats.live_allocs);
        state_.counters["peak_bytes"]      = static_cast<double>(stats.peak_bytes);
        state_.counters["retained_bytes"]  = static_cast<double>(stats.retained_bytes);
        state_.counters["retained_allocs"] = static_cast<double>(stats.retained_allocs);
        state_.counters["alloc_bytes"]     = static_cast<double>(stats.alloc_bytes);
        state_.counters["alloc_count"]     = static_cast<double>(stats.alloc_count);
        state_.counters["bytes_per_elem"]
            = elem_count_ > 0 ?
                  static_cast<double>(
                      stats.retained_bytes > 0 ? stats.retained_bytes : stats.peak_bytes
                  ) / static_cast<double>(elem_count_) :
                  0.0;
        published_ = true;
        benchmark::ClobberMemory();
#endif
    }

    ~MemoryScope() {
#if defined(PYVEC_BENCH_TRACK_MEMORY)
        if (!published_) { memory_stats().epoch = 0; }
#endif
    }

private:
    benchmark::State& state_;
    std::size_t       elem_count_;
#if defined(PYVEC_BENCH_TRACK_MEMORY)
    bool published_ = false;
#endif
};

struct Note {
    int time;
    int duration;
    int pitch;
};

static_assert(std::is_trivially_destructible_v<Note> && sizeof(Note) <= 64);
static_assert(
    std::is_trivially_default_constructible_v<Note> && std::is_trivially_copyable_v<Note>
);

struct PackedNote {
    std::uint32_t time;
    std::uint32_t duration;
    std::int8_t   pitch;
    std::uint8_t  velocity;
    std::uint8_t  pad[2];
};

struct Record {
    std::array<std::uint64_t, 12> words{};
    [[nodiscard]] std::uint64_t   key() const noexcept { return words[0]; }
};

static_assert(std::is_trivially_destructible_v<Record> && sizeof(Record) > 64);

void check(bool condition, const char* message) {
    if (!condition) { throw std::runtime_error(message); }
}

void check_notes_equal(
    const std::vector<Note>& expected, const std::vector<Note>& actual, const char* message
) {
    check(expected.size() == actual.size(), message);
    for (std::size_t i = 0; i < expected.size(); ++i) {
        check(
            expected[i].time == actual[i].time && expected[i].duration == actual[i].duration
                && expected[i].pitch == actual[i].pitch,
            message
        );
    }
}

template<typename Seq>
[[nodiscard]] std::vector<Note> copy_by_index(const Seq& seq) {
    std::vector<Note> values(seq.size());
    for (std::size_t i = 0; i < seq.size(); ++i) { values[i] = seq[i]; }
    return values;
}

[[nodiscard]] PackedNote pack_note(const Note& elem) {
    return PackedNote{
        static_cast<std::uint32_t>(elem.time),
        static_cast<std::uint32_t>(elem.duration),
        static_cast<std::int8_t>(elem.pitch),
        static_cast<std::uint8_t>(elem.pitch & 0x7f),
        {0, 0},
    };
}

void check_packed_equal(
    const std::vector<PackedNote>& expected,
    const std::vector<PackedNote>& actual,
    const char*                    message
) {
    check(expected.size() == actual.size(), message);
    for (std::size_t i = 0; i < expected.size(); ++i) {
        check(
            expected[i].time == actual[i].time && expected[i].duration == actual[i].duration
                && expected[i].pitch == actual[i].pitch
                && expected[i].velocity == actual[i].velocity
                && expected[i].pad[0] == actual[i].pad[0] && expected[i].pad[1] == actual[i].pad[1],
            message
        );
    }
}

[[nodiscard]] std::vector<Note> make_notes(std::size_t count, std::uint32_t seed = 1) {
    std::mt19937      rng(seed);
    std::vector<Note> values(count);
    for (std::size_t i = 0; i < count; ++i) {
        values[i] = Note{
            static_cast<int>(rng() % std::max<std::size_t>(1, count)),
            120 + static_cast<int>(i & 63U),
            36 + static_cast<int>(i % 72U),
        };
    }
    return values;
}

[[nodiscard]] std::vector<Record> make_records(std::size_t count, std::uint32_t seed = 2) {
    std::mt19937_64     rng(seed);
    std::vector<Record> values(count);
    for (std::size_t i = 0; i < count; ++i) {
        values[i].words[0] = rng() % std::max<std::size_t>(1, count);
        for (std::size_t w = 1; w < values[i].words.size(); ++w) {
            values[i].words[w] = static_cast<std::uint64_t>(i * 131 + w);
        }
    }
    return values;
}

template<typename T>
[[nodiscard]] pyvec::PyVec<T> make_flat(const std::vector<T>& values) {
    if constexpr (std::constructible_from<pyvec::PyVec<T>, std::vector<T>&&>) {
        return pyvec::PyVec<T>(std::vector<T>(values));
    } else {
        return pyvec::PyVec<T>::adopt(std::vector<T>(values));
    }
}

template<typename Seq>
[[nodiscard]] auto get_shared_handle(Seq& seq, std::size_t i) {
    if constexpr (requires { seq.at_shared(i); }) {
        return seq.at_shared(i);
    } else {
        return seq.share(i);
    }
}

template<typename Seq>
[[nodiscard]] auto pop_shared_handle(Seq& seq, std::size_t i) {
    if constexpr (requires { seq.pop_shared(i); }) {
        return seq.pop_shared(i);
    } else {
        return seq.pop(i);
    }
}

template<typename T, typename Arg>
[[nodiscard]] std::shared_ptr<T> make_shared_handle(const Arg& arg) {
    using namespace pyvec;
    using namespace pyvec_compat;
    if constexpr (requires { make_handle<T>(arg); }) {
        return make_handle<T>(arg);
    } else {
        return make_pinned<T>(arg);
    }
}

template<typename T>
[[nodiscard]] pyvec::PyVec<T> make_paged(const std::vector<T>& values) {
    auto seq = make_flat(values);
    if (!seq.empty()) {
        auto pin = get_shared_handle(seq, 0);
        benchmark::DoNotOptimize(pin);
    }
    return seq;
}

template<typename T>
[[nodiscard]] pyvec::PyVec<T> make_indirect_ordered(const std::vector<T>& values) {
    auto seq = make_paged(values);
    seq.reverse();
    seq.reverse();
    return seq;
}

[[nodiscard]] pyvec::PyVec<Note> make_indirect_shuffled(const std::vector<Note>& values) {
    auto seq = make_paged(values);
    seq.sort([](const Note& a, const Note& b) { return a.time < b.time; });
    return seq;
}

constexpr int edited_appends = 3;

void edit_paged_notes(pyvec::PyVec<Note>& seq, int max_time) {
    seq.insert(seq.size() / 2, Note{max_time + 1, 0, 0});
    seq.erase(seq.size() / 4);
    for (int i = 1; i <= edited_appends; ++i) { seq.push_back(Note{max_time + 1 + i, 0, 0}); }
}

[[nodiscard]] pyvec::PyVec<Note> make_indirect_edited(const std::vector<Note>& values) {
    auto sorted = values;
    std::ranges::sort(sorted, {}, &Note::time);
    auto seq = make_paged(sorted);
    edit_paged_notes(seq, sorted.back().time);
    check(
        !seq.is_flat() && seq.size() == values.size() + edited_appends,
        "edited indirect precondition"
    );
    return seq;
}

template<typename Seq>
void flatten_edited(Seq& seq) {
    if constexpr (requires { seq.try_flatten(); }) {
        check(seq.try_flatten(), "edited indirect flatten precondition");
    } else {
        seq = Seq(seq);
    }
}

template<typename T, typename MakeHandle>
[[nodiscard]] std::vector<std::shared_ptr<T>> make_handles(
    const std::vector<T>& values, MakeHandle make_handle
) {
    std::vector<std::shared_ptr<T>> handles;
    handles.reserve(values.size());
    for (const auto& v : values) { handles.push_back(make_handle(v)); }
    return handles;
}

template<typename BuildSeq, typename ReadElem>
void bench_scan(
    benchmark::State& state,
    std::size_t       n,
    BuildSeq          build_seq,
    ReadElem          read_elem,
    std::size_t       added_notes = 0
) {
    const auto  values = make_notes(n);
    const auto  items  = n + added_notes;
    MemoryScope mem(state, items);
    const auto  seq = build_seq(values);
    mem.publish();
    check(seq.size() == items, "scan precondition");
    for (auto _ : state) {
        std::uint64_t sum = 0;
        for (const auto& elem : seq) { sum += read_elem(elem); }
        benchmark::DoNotOptimize(sum);
    }
    state.SetItemsProcessed(state.iterations() * static_cast<std::int64_t>(items));
}

template<typename BuildSeq>
void bench_pack(
    benchmark::State& state, std::size_t n, BuildSeq build_seq, std::size_t added_notes = 0
) {
    const auto  values = make_notes(n);
    const auto  items  = n + added_notes;
    MemoryScope mem(state, items);
    const auto  seq = build_seq(values);
    check(seq.size() == items, "pack precondition");
    const auto              reference = copy_by_index(seq);
    std::vector<PackedNote> expected(items);
    std::vector<PackedNote> out(items);
    for (std::size_t i = 0; i < items; ++i) { expected[i] = pack_note(reference[i]); }
    std::size_t checked_index = 0;
    for (const auto& elem : seq) { out[checked_index++] = pack_note(elem); }
    check_packed_equal(expected, out, "pack equivalence");
    mem.publish();
    for (auto _ : state) {
        std::size_t i = 0;
        for (const auto& elem : seq) { out[i++] = pack_note(elem); }
        benchmark::DoNotOptimize(out.data());
        benchmark::ClobberMemory();
    }
    state.SetItemsProcessed(state.iterations() * static_cast<std::int64_t>(items));
}

template<typename BuildSeq>
void bench_copy_out(
    benchmark::State& state, std::size_t n, BuildSeq build_seq, std::size_t added_notes = 0
) {
    const auto  values = make_notes(n);
    const auto  items  = n + added_notes;
    MemoryScope mem(state, items);
    const auto  seq = build_seq(values);
    check(seq.size() == items, "copy-out precondition");
    const auto copy = [&] {
        if constexpr (requires { seq.to_vector(); }) {
            return seq.to_vector();
        } else {
            return std::vector<Note>(seq.begin(), seq.end());
        }
    };
    const auto copied = copy();
    check_notes_equal(copy_by_index(seq), copied, "copy-out equivalence");
    mem.publish();
    for (auto _ : state) {
        auto out = copy();
        benchmark::DoNotOptimize(out);
    }
    state.SetItemsProcessed(state.iterations() * static_cast<std::int64_t>(items));
}

template<typename MakeResult>
void bench_construct(benchmark::State& state, std::size_t n, MakeResult make_result) {
    for (auto _ : state) {
        MemoryScope mem(state, n);
        auto        result = make_result();
        mem.publish();
        benchmark::DoNotOptimize(result);
    }
    state.SetItemsProcessed(state.iterations() * static_cast<std::int64_t>(n));
}

// Isolates both setup and target destruction outside the timed region.
template<typename Prepare, typename Mutate>
void bench_mutate(benchmark::State& state, std::size_t items, Prepare prepare, Mutate mutate) {
    for (auto _ : state) {
        state.PauseTiming();
        {
            auto target = prepare();
            state.ResumeTiming();
            MemoryScope mem(state, items);
            mutate(target);
            mem.publish();
            benchmark::DoNotOptimize(target);
            state.PauseTiming();
        }
        state.ResumeTiming();
    }
    state.SetItemsProcessed(state.iterations() * static_cast<std::int64_t>(items));
}

void register_all_benchmarks() {
    auto add = [](const std::string& name, auto fn) {
        benchmark::RegisterBenchmark(name, std::move(fn))->Unit(benchmark::kNanosecond);
    };

    const auto note_time     = [](const Note& v) { return static_cast<std::uint64_t>(v.time); };
    const auto ptr_note_time = [](const auto& p) { return static_cast<std::uint64_t>(p->time); };
    const auto note_less     = [](const Note& a, const Note& b) { return a.time < b.time; };
    const auto ptr_note_less = [](const auto& a, const auto& b) { return a->time < b->time; };
    const auto rec_less      = [](const Record& a, const Record& b) { return a.key() < b.key(); };
    const auto ptr_rec_less  = [](const auto& a, const auto& b) { return a->key() < b->key(); };
    const auto pin_note      = [](const Note& v) { return make_shared_handle<Note>(v); };
    const auto share_note    = [](const Note& v) { return std::make_shared<Note>(v); };
    const auto share_rec     = [](const Record& v) { return std::make_shared<Record>(v); };

    // --- PR regression suite (32 PyVec cases) ---
    add("scan/flat/100000",
        [=](benchmark::State& s) { bench_scan(s, 100'000, make_flat<Note>, note_time); });
    add("scan/paged/100000",
        [=](benchmark::State& s) { bench_scan(s, 100'000, make_paged<Note>, note_time); });
    add("scan/indirect-shuffled/100000",
        [=](benchmark::State& s) { bench_scan(s, 100'000, make_indirect_shuffled, note_time); });
    add("scan/indirect-edited/100000", [=](benchmark::State& s) {
        bench_scan(s, 100'000, make_indirect_edited, note_time, edited_appends);
    });
    add("scan/indirect-edited-flattened/100000", [=](benchmark::State& s) {
        bench_scan(
            s,
            100'000,
            [](const auto& values) {
                auto seq = make_indirect_edited(values);
                flatten_edited(seq);
                return seq;
            },
            note_time,
            edited_appends
        );
    });
    add("scan/pack-flat/100000",
        [=](benchmark::State& s) { bench_pack(s, 100'000, make_flat<Note>); });
    add("scan/pack-paged/100000",
        [=](benchmark::State& s) { bench_pack(s, 100'000, make_paged<Note>); });
    add("scan/pack-indirect-edited/100000",
        [=](benchmark::State& s) { bench_pack(s, 100'000, make_indirect_edited, edited_appends); });
    add("scan/copy-out-flat/100000",
        [=](benchmark::State& s) { bench_copy_out(s, 100'000, make_flat<Note>); });
    add("scan/copy-out-paged/100000",
        [=](benchmark::State& s) { bench_copy_out(s, 100'000, make_paged<Note>); });
    add("scan/copy-out-indirect-edited/100000", [=](benchmark::State& s) {
        bench_copy_out(s, 100'000, make_indirect_edited, edited_appends);
    });
    add("scan/indirect-external/50000", [=](benchmark::State& s) {
        const auto         handles = make_handles(make_notes(50'000), pin_note);
        MemoryScope        mem(s, handles.size());
        pyvec::PyVec<Note> seq;
        seq.extend_shared(handles);
        mem.publish();
        check(seq.size() == handles.size(), "scan external precondition");
        for (auto _ : s) {
            std::uint64_t sum = 0;
            for (const auto& elem : seq) { sum += note_time(elem); }
            benchmark::DoNotOptimize(sum);
        }
        s.SetItemsProcessed(s.iterations() * static_cast<std::int64_t>(handles.size()));
    });

    add("alloc/push-back-flat/100000", [](benchmark::State& s) {
        const auto values = make_notes(100'000);
        bench_construct(s, values.size(), [&] {
            pyvec::PyVec<Note> seq;
            seq.reserve(values.size());
            for (const auto& v : values) { seq.push_back(v); }
            return seq;
        });
    });
    add("alloc/push-back-paged/100000", [](benchmark::State& s) {
        const auto values = make_notes(100'000);
        bench_construct(s, values.size(), [&] {
            pyvec::PyVec<Note> seq;
            seq.push_back(values[0]);
            auto pin = get_shared_handle(seq, 0);
            benchmark::DoNotOptimize(pin);
            seq.reserve(values.size());
            for (std::size_t i = 1; i < values.size(); ++i) { seq.push_back(values[i]); }
            return seq;
        });
    });
    add("alloc/make-pinned/100000", [=](benchmark::State& s) {
        const auto values = make_notes(100'000);
        bench_construct(s, values.size(), [&] { return make_handles(values, pin_note); });
    });
    add("alloc/promote-note/100000", [](benchmark::State& s) {
        const auto values = make_notes(100'000);
        bench_mutate(
            s,
            values.size(),
            [&] { return make_flat(values); },
            [](auto& seq) {
                auto h = get_shared_handle(seq, 0);
                benchmark::DoNotOptimize(h);
            }
        );
    });
    add("alloc/promote-record/10000", [](benchmark::State& s) {
        const auto values = make_records(10'000);
        bench_mutate(
            s,
            values.size(),
            [&] { return make_flat(values); },
            [](auto& seq) {
                auto h = get_shared_handle(seq, 0);
                benchmark::DoNotOptimize(h);
            }
        );
    });

    add("handles/extend-shared/50000", [=](benchmark::State& s) {
        const auto handles = make_handles(make_notes(50'000), pin_note);
        bench_construct(s, handles.size(), [&] {
            pyvec::PyVec<Note> seq;
            seq.extend_shared(handles);
            return seq;
        });
    });
    add("handles/slice-shared/100000", [](benchmark::State& s) {
        auto seq = make_paged(make_notes(100'000));
        bench_construct(s, 50'000, [&] {
            return seq.slice_shared(pyvec::Slice{10'000, 50'000, 1});
        });
    });
    add("handles/slice-shared-strided/100000", [](benchmark::State& s) {
        auto seq = make_paged(make_notes(100'000));
        bench_construct(s, 50'000, [&] { return seq.slice_shared(pyvec::Slice{0, 50'000, 2}); });
    });
    add("handles/replace-slice/50000", [=](benchmark::State& s) {
        const auto base         = make_notes(50'000);
        const auto replacements = make_handles(make_notes(10'000, 7), pin_note);
        bench_mutate(
            s,
            10'000,
            [&] { return make_paged(base); },
            [&](auto& seq) {
                seq.replace_slice_shared(pyvec::Slice{15'000, 10'000, 1}, replacements);
            }
        );
    });

    add("reorder/sort-flat-note/100000", [=](benchmark::State& s) {
        const auto base = make_notes(100'000);
        bench_mutate(
            s, base.size(), [&] { return make_flat(base); }, [=](auto& seq) { seq.sort(note_less); }
        );
    });
    add("reorder/sort-paged-note/100000", [=](benchmark::State& s) {
        const auto base = make_notes(100'000);
        bench_mutate(
            s,
            base.size(),
            [&] { return make_paged(base); },
            [=](auto& seq) { seq.sort(note_less); }
        );
    });
    add("reorder/sort-paged-record/20000", [=](benchmark::State& s) {
        const auto base = make_records(20'000);
        bench_mutate(
            s, base.size(), [&] { return make_paged(base); }, [=](auto& seq) { seq.sort(rec_less); }
        );
    });
    add("reorder/sort-indirect-edited/100000", [=](benchmark::State& s) {
        const auto values = make_notes(100'000);
        bench_mutate(
            s,
            values.size() + edited_appends,
            [&] { return make_indirect_edited(values); },
            [=](auto& seq) { seq.sort(note_less); }
        );
    });

    add("flatten/indirect-edited/100000", [](benchmark::State& s) {
        const auto values = make_notes(100'000);
        bench_mutate(
            s,
            values.size() + edited_appends,
            [&] { return make_indirect_edited(values); },
            flatten_edited<pyvec::PyVec<Note>>
        );
    });
    add("mutate/erase-if-paged/100000", [](benchmark::State& s) {
        const auto values = make_notes(100'000);
        bench_mutate(
            s,
            values.size(),
            [&] { return make_paged(values); },
            [](auto& seq) {
                auto removed = seq.erase_if([](const Note& n) { return (n.time & 1) == 0; });
                benchmark::DoNotOptimize(removed);
            }
        );
    });
    add("mutate/edit-paged/100000", [](benchmark::State& s) {
        auto values = make_notes(100'000);
        std::ranges::sort(values, {}, &Note::time);
        const auto max_time = values.back().time;
        bench_mutate(
            s,
            values.size() + edited_appends,
            [&] { return make_paged(values); },
            [=](auto& seq) { edit_paged_notes(seq, max_time); }
        );
    });
    add("mutate/churn-indirect/20000", [=](benchmark::State& s) {
        const auto handles = make_handles(make_notes(20'000), pin_note);
        bench_mutate(
            s,
            4'000,
            [&] {
                pyvec::PyVec<Note> seq;
                seq.extend_shared(handles);
                return seq;
            },
            [&](auto& seq) {
                std::uint64_t sum = 0;
                for (std::size_t i = 0; i < 4'000; ++i) {
                    auto popped = pop_shared_handle(seq, seq.size() - 1);
                    sum += static_cast<std::uint64_t>(popped->time);
                    seq.push_back_shared(handles[i]);
                }
                benchmark::DoNotOptimize(sum);
            }
        );
    });
    add("mutate/deep-copy-indirect/100000", [](benchmark::State& s) {
        const auto seq = make_indirect_shuffled(make_notes(100'000));
        bench_construct(s, 100'000, [&] { return pyvec::PyVec<Note>(seq); });
    });

    add("memory/footprint-paged/100000", [](benchmark::State& s) {
        const auto values = make_notes(100'000);
        bench_construct(s, values.size(), [&] { return make_paged(values); });
    });
    add("memory/reclaim-slice/100000", [](benchmark::State& s) {
        const auto values = make_notes(100'000);
        bench_construct(s, 25'000, [&] {
            pyvec::PyVec<Note> sliced;
            {
                auto source = make_paged(values);
                sliced      = source.slice_shared(pyvec::Slice{0, 25'000, 1});
            }
            check(sliced.size() == 25'000, "reclaim slice size");
            return sliced;
        });
    });

    // --- Local container baseline comparisons ---
    add("baseline/scan-note/std-vector/100000", [=](benchmark::State& s) {
        bench_scan(s, 100'000, [](const auto& v) { return std::vector<Note>(v); }, note_time);
    });
    add("baseline/pack-note/std-vector/100000", [=](benchmark::State& s) {
        bench_pack(s, 100'000, [](const auto& v) { return std::vector<Note>(v); });
    });
    add("baseline/copy-out-note/std-vector/100000", [=](benchmark::State& s) {
        bench_copy_out(s, 100'000, [](const auto& v) { return std::vector<Note>(v); });
    });
    add("baseline/scan-note/std-deque/100000", [=](benchmark::State& s) {
        bench_scan(
            s,
            100'000,
            [](const auto& v) { return std::deque<Note>(v.begin(), v.end()); },
            note_time
        );
    });
    add("baseline/scan-note/std-vector-shared/100000", [=](benchmark::State& s) {
        bench_scan(
            s, 100'000, [=](const auto& v) { return make_handles(v, share_note); }, ptr_note_time
        );
    });
    add("baseline/scan-note/pyvec-flat/100000",
        [=](benchmark::State& s) { bench_scan(s, 100'000, make_flat<Note>, note_time); });
    add("baseline/scan-note/pyvec-paged/100000",
        [=](benchmark::State& s) { bench_scan(s, 100'000, make_paged<Note>, note_time); });
    add("baseline/scan-note/pyvec-indirect-ordered/100000", [=](benchmark::State& s) {
        bench_scan(s, 100'000, make_indirect_ordered<Note>, note_time);
    });
    add("baseline/scan-note/pyvec-indirect-shuffled/100000",
        [=](benchmark::State& s) { bench_scan(s, 100'000, make_indirect_shuffled, note_time); });
    add("baseline/scan-note/pyvec-indirect-edited/100000", [=](benchmark::State& s) {
        bench_scan(s, 100'000, make_indirect_edited, note_time, edited_appends);
    });

    add("baseline/construct-handle/pyvec-pinned/100000", [=](benchmark::State& s) {
        const auto values = make_notes(100'000);
        bench_construct(s, values.size(), [&] { return make_handles(values, pin_note); });
    });
    add("baseline/construct-handle/std-make-shared/100000", [=](benchmark::State& s) {
        const auto values = make_notes(100'000);
        bench_construct(s, values.size(), [&] { return make_handles(values, share_note); });
    });

    add("baseline/push-back-note/std-vector/100000", [](benchmark::State& s) {
        const auto values = make_notes(100'000);
        bench_construct(s, values.size(), [&] {
            std::vector<Note> seq;
            seq.reserve(values.size());
            for (const auto& v : values) { seq.push_back(v); }
            return seq;
        });
    });
    add("baseline/push-back-note/pyvec-flat/100000", [](benchmark::State& s) {
        const auto values = make_notes(100'000);
        bench_construct(s, values.size(), [&] {
            pyvec::PyVec<Note> seq;
            seq.reserve(values.size());
            for (const auto& v : values) { seq.push_back(v); }
            return seq;
        });
    });
    add("baseline/push-back-note/pyvec-paged/100000", [](benchmark::State& s) {
        const auto values = make_notes(100'000);
        bench_construct(s, values.size(), [&] {
            pyvec::PyVec<Note> seq;
            seq.push_back(values[0]);
            auto pin = get_shared_handle(seq, 0);
            benchmark::DoNotOptimize(pin);
            seq.reserve(values.size());
            for (std::size_t i = 1; i < values.size(); ++i) { seq.push_back(values[i]); }
            return seq;
        });
    });
    add("baseline/push-back-note/std-vector-shared/100000", [=](benchmark::State& s) {
        const auto values = make_notes(100'000);
        bench_construct(s, values.size(), [&] { return make_handles(values, share_note); });
    });

    add("baseline/sort-note/std-vector/100000", [=](benchmark::State& s) {
        const auto base = make_notes(100'000);
        bench_mutate(
            s,
            base.size(),
            [&] { return base; },
            [=](auto& seq) { std::stable_sort(seq.begin(), seq.end(), note_less); }
        );
    });
    add("baseline/sort-note/pyvec-flat/100000", [=](benchmark::State& s) {
        const auto base = make_notes(100'000);
        bench_mutate(
            s, base.size(), [&] { return make_flat(base); }, [=](auto& seq) { seq.sort(note_less); }
        );
    });
    add("baseline/sort-note/pyvec-paged/100000", [=](benchmark::State& s) {
        const auto base = make_notes(100'000);
        bench_mutate(
            s,
            base.size(),
            [&] { return make_paged(base); },
            [=](auto& seq) { seq.sort(note_less); }
        );
    });
    add("baseline/sort-note/std-vector-shared/100000", [=](benchmark::State& s) {
        const auto base = make_handles(make_notes(100'000), share_note);
        bench_mutate(
            s,
            base.size(),
            [&] { return base; },
            [=](auto& seq) { std::stable_sort(seq.begin(), seq.end(), ptr_note_less); }
        );
    });

    add("baseline/sort-record/std-vector/20000", [=](benchmark::State& s) {
        const auto base = make_records(20'000);
        bench_mutate(
            s,
            base.size(),
            [&] { return base; },
            [=](auto& seq) { std::stable_sort(seq.begin(), seq.end(), rec_less); }
        );
    });
    add("baseline/sort-record/pyvec-flat/20000", [=](benchmark::State& s) {
        const auto base = make_records(20'000);
        bench_mutate(
            s, base.size(), [&] { return make_flat(base); }, [=](auto& seq) { seq.sort(rec_less); }
        );
    });
    add("baseline/sort-record/pyvec-paged/20000", [=](benchmark::State& s) {
        const auto base = make_records(20'000);
        bench_mutate(
            s, base.size(), [&] { return make_paged(base); }, [=](auto& seq) { seq.sort(rec_less); }
        );
    });
    add("baseline/sort-record/std-vector-shared/20000", [=](benchmark::State& s) {
        const auto base = make_handles(make_records(20'000), share_rec);
        bench_mutate(
            s,
            base.size(),
            [&] { return base; },
            [=](auto& seq) { std::stable_sort(seq.begin(), seq.end(), ptr_rec_less); }
        );
    });

    add("baseline/append-shared/std-vector-shared/50000", [=](benchmark::State& s) {
        const auto handles = make_handles(make_notes(50'000), pin_note);
        bench_construct(s, handles.size(), [&] {
            std::vector<std::shared_ptr<Note>> seq;
            seq.insert(seq.end(), handles.begin(), handles.end());
            return seq;
        });
    });
    add("baseline/append-shared/pyvec-extend-shared/50000", [=](benchmark::State& s) {
        const auto handles = make_handles(make_notes(50'000), pin_note);
        bench_construct(s, handles.size(), [&] {
            pyvec::PyVec<Note> seq;
            seq.extend_shared(handles);
            return seq;
        });
    });

    add("baseline/slice-shared/std-vector-shared/100000", [=](benchmark::State& s) {
        const auto seq = make_handles(make_notes(100'000), share_note);
        bench_construct(s, 50'000, [&] {
            return std::vector<std::shared_ptr<Note>>(seq.begin() + 10'000, seq.begin() + 60'000);
        });
    });
    add("baseline/slice-shared/pyvec-slice-shared/100000", [](benchmark::State& s) {
        auto seq = make_paged(make_notes(100'000));
        bench_construct(s, 50'000, [&] {
            return seq.slice_shared(pyvec::Slice{10'000, 50'000, 1});
        });
    });
}

}   // namespace

// NOLINTNEXTLINE(bugprone-exception-escape)
int main(int argc, char** argv) {
    register_all_benchmarks();
    benchmark::Initialize(&argc, argv);
    if (benchmark::ReportUnrecognizedArguments(argc, argv)) { return 1; }
    benchmark::RunSpecifiedBenchmarks();
    benchmark::Shutdown();
    return 0;
}
