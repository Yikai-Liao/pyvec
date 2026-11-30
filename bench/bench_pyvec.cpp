#include <pyvec/pyvec.hpp>

#include <cstddef>
#include <memory>
#include <random>
#include <vector>

#include <nanobench.h>

namespace {

struct Note {
    int time;
    int duration;
    int pitch;
};

}   // namespace

// NOLINTNEXTLINE(bugprone-exception-escape)
int main() {
    const std::size_t count = 200'000;
    std::mt19937      random(1);
    std::vector<Note> values(count);
    for (auto& value : values) { value = {static_cast<int>(random() % count), 120, 60}; }
    std::vector<std::shared_ptr<Note>> handles;
    for (std::size_t i = 0; i < count / 20; ++i) {
        handles.push_back(pyvec::make_pinned<Note>(values[i]));
    }

    auto        flat       = pyvec::PyVec<Note>::adopt(std::vector<Note>(values));
    const auto& flat_view  = flat;
    auto        paged      = flat;
    auto        pin        = paged.share(0);
    const auto& paged_view = paged;
    auto        scan       = [](const auto& notes) {
        long long sum = 0;
        for (const auto& note : notes) { sum += note.time; }
        ankerl::nanobench::doNotOptimizeAway(sum);
    };

    ankerl::nanobench::Bench bench;
    bench.run("scan std::vector", [&] { scan(values); });
    bench.run("scan flat pyvec", [&] { scan(flat_view); });
    bench.run("scan paged pyvec", [&] { scan(paged_view); });
    bench.run("append shared handles", [&] {
        pyvec::PyVec<Note> notes;
        for (const auto& handle : handles) { notes.push_back_shared(handle); }
        ankerl::nanobench::doNotOptimizeAway(notes);
    });
    bench.run("append shared handles in bulk", [&] {
        pyvec::PyVec<Note> notes;
        notes.extend_shared(handles);
        ankerl::nanobench::doNotOptimizeAway(notes);
    });
    bench.run("stable sort random notes", [&] {
        auto notes = flat;
        notes.sort([](const Note& a, const Note& b) { return a.time < b.time; });
        ankerl::nanobench::doNotOptimizeAway(notes);
    });
    bench.run("construct shared notes", [&] {
        std::vector<std::shared_ptr<Note>> notes;
        notes.reserve(count);
        for (const auto& value : values) { notes.push_back(std::make_shared<Note>(value)); }
        ankerl::nanobench::doNotOptimizeAway(notes);
    });
    bench.run("construct pinned notes", [&] {
        std::vector<std::shared_ptr<Note>> notes;
        notes.reserve(count);
        for (const auto& value : values) { notes.push_back(pyvec::make_pinned<Note>(value)); }
        ankerl::nanobench::doNotOptimizeAway(notes);
    });
}
