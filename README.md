<p align="center">
  <img src="assets/logo.svg" width="144" alt="pyvec logo: sequence slots linked to two fixed-size pages">
</p>

<h1 align="center">pyvec</h1>

<p align="center">
  <strong>Contiguous-until-shared C++20 sequence with stable owning handles.</strong><br>
  Adopt a <code>std::vector&lt;T&gt;</code> in O(1), stay flat while unshared, and promote lazily once owning handles are taken.
</p>

<p align="center">
  <a href="https://github.com/Yikai-Liao/pyvec/actions/workflows/ci.yml"><img src="https://github.com/Yikai-Liao/pyvec/actions/workflows/ci.yml/badge.svg" alt="CI"></a>
  <a href="LICENSE"><img src="https://img.shields.io/badge/license-MIT-blue.svg" alt="License: MIT"></a>
  <img src="https://img.shields.io/badge/C%2B%2B-20-blue.svg" alt="C++20">
  <img src="https://img.shields.io/badge/CMake-3.21%2B-orange.svg" alt="CMake 3.21+">
</p>

> [!NOTE]
> 0.2 replaces the legacy `<pyvec.hpp>` header and `pycontainer::pyvec` type with `<pyvec/pyvec.hpp>` and `pyvec::PyVec<T>`. Normalize Python negative indices and slice bounds in the binding layer before calling pyvec.

## Why pyvec

`std::vector<T>` stores values contiguously, so references and pointers dangle on growth, erasure, or reordering. `std::vector<std::shared_ptr<T>>` gives language bindings stable references to mutable elements, but pays one heap allocation per element and pointer chasing on every scan even when nothing is aliased.

pyvec keeps values in a contiguous `std::vector<T>` until an operation takes or writes owning handles, then promotes lazily through three storage modes: flat (`std::vector<T>`), direct paged storage, and indirect slot-order storage.

- **O(1) vector transfer and contiguous fast path.** `PyVec<T>(std::vector<T>&&)` transfers an existing vector without copying (and `extract_flat() &&` moves it back out while flat); `is_flat()`, `flat_span()`, and `flat_data()` expose contiguous memory while unshared.
- **Stable owning handles.** `at_shared()`, `pop_shared()`, `handles()`, and `make_handle<T>()` return `std::shared_ptr<T>` handles that survive reordering, erasure, and container destruction, and may be released on another thread.
- **Explicit aliasing vs. independent copies.** Value operations (`push_back`, `emplace_back`, `pop_back`, `insert`, `append_range`, copy construction, copy assignment) manage independent elements. `shallow_copy()`, `slice_shared()`, `set_shared()`, and `*_shared` methods preserve aliases.
- **Slot reordering without moving values.** Member `sort()`, `reverse()`, and `permute()` (gather semantics for Python `sort(key=...)` / `argsort`) reorder slots while keeping handles bound to the same objects. Generic algorithms that assign through value iterators mutate values in place across all aliases to those slots.
- **Batched storage for small trivial types, prompt destruction for others.** Trivially destructible types with `sizeof(T) <= 64` pack into 4 KiB pages (both in paged storage and in `make_handle<T>`). Larger or non-trivially destructible types have independent owners so erasing a slot destroys `T` as soon as its last handle exits, even while a neighboring slot remains pinned.
- **Strong exception safety.** Structural promotions and multi-element edits stage allocations and potentially throwing copies before committing; invalid indices, slices, null handles, or throwing comparators and predicates leave layout and values unchanged.
- **Header-only C++20.** Single header `<pyvec/pyvec.hpp>` with no runtime dependencies beyond the C++20 standard library; requires CMake 3.21 or newer for package integration.

## Quick start

```cpp
#include <pyvec/pyvec.hpp>

int main() {
    pyvec::PyVec<int> values{3, 1, 2};
    auto first = values.at_shared(0);
    values.sort();
    values.push_back_shared(first);
    *first = 9;
    return values[2] == 9 && values[3] == 9 ? 0 : 1;
}
```

### Requirements and compiler support

`pyvec` requires C++20 and CMake 3.21 or newer. The tightest standard-library requirement in `<pyvec/pyvec.hpp>` is C++20 `std::make_shared_for_overwrite` (P1020R1/P1973R1), alongside `constinit`, `std::construct_at`, `std::bit_floor`, `std::span`, and `<compare>`.

| Toolchain | Minimum version | Limiting C++20 feature |
|---|---|---|
| GCC (libstdc++) | 12 | `std::make_shared_for_overwrite` (GCC 11 only ships `make_unique_for_overwrite`) |
| Clang (libc++) | 16 (or Clang 12+ with libstdc++ 12+) | `std::make_shared_for_overwrite` in libc++ 16 |
| Apple Clang | 15 (Xcode 15) | `std::make_shared_for_overwrite` in Xcode 15 libc++ |
| MSVC | 19.29 (Visual Studio 2019 16.11) | `/std:c++20`, `constinit`, and `std::construct_at` (`make_shared_for_overwrite` landed in 16.9) |
| CMake | 3.21 | `cmake_minimum_required(VERSION 3.21)` (exercised in CI with 3.21.4) |

CI exercises current GitHub-hosted compilers on Linux, macOS, and Windows rather than every minimum version above.

### Add pyvec with CMake

#### Option 1: Embed with `add_subdirectory()` or `FetchContent`

Add a checkout to your build and link `pyvec::pyvec`:

```cmake
add_subdirectory(path/to/pyvec)
target_link_libraries(my_target PRIVATE pyvec::pyvec)
```

Or pull it through `FetchContent_MakeAvailable(pyvec)` and link `pyvec::pyvec`.

#### Option 2: Install and use `find_package()`

Build the release preset (uses Ninja) and install the headers and CMake package into a prefix of your choice:

```sh
cmake --preset release
cmake --install build/release --prefix /path/to/prefix
```

Pass the prefix to the consumer with `CMAKE_PREFIX_PATH`:

```cmake
find_package(pyvec 0.2 CONFIG REQUIRED)
target_link_libraries(my_target PRIVATE pyvec::pyvec)
```

`PYVEC_INSTALL` defaults to `ON` for stand-alone builds and `OFF` for embedded builds. `PYVEC_BUILD_TESTS` and `PYVEC_BUILD_BENCHMARKS` default to `OFF`; enabling them fetches Catch2 and Google Benchmark, respectively.

### API overview

| API | Use |
|---|---|
| `PyVec(std::vector<T>&&)` / `PyVec{...}` / `extract_flat() &&` | Transfer a vector into flat storage in O(1), construct from values, or move it back out while flat |
| `is_flat()`, `flat_span()`, `flat_data()` | Inspect contiguous storage (`std::nullopt` / `nullptr` once promoted) |
| `try_flatten()` | Return to contiguous storage when no handle outside the sequence remains; `false` leaves storage unchanged |
| `operator[]`, `at`, `front`, `back` | Unchecked (`[]`, `front`, `back`) or bounds-checked (`at`) element access |
| `begin` / `end`, `rbegin` / `rend` | Random-access value iterators; assigning mutates elements in place |
| `handles()`, `share_begin` / `share_end` | Random-access range / iterators yielding owning `std::shared_ptr<T>` handles |
| `at_shared(i)`, `set_shared(i, h)` | Borrow an owning handle to slot `i`, or replace slot `i` with an alias |
| `push_back`, `emplace_back`, `pop_back`, `insert`, `append_range` | Append, pop, or insert independent values (supports any `std::ranges::input_range`) |
| `push_back_shared`, `pop_shared(i)`, `insert_shared`, `extend_shared` | Append, pop, or insert owning handles, preserving aliases |
| `erase(i)`, `erase_if(pred)`, `pyvec::erase_if`, `clear()` | Remove slots and release container owners |
| `shallow_copy()`, `slice_shared(slice)` | Create a sequence aliasing all or selected slots |
| `replace_slice_shared(slice, src)`, `erase_slice(slice)` | Replace or remove slots selected by a normalized `Slice` |
| `sort(comp)`, `reverse()`, `permute(indices)` | Reorder slots in place (gather semantics for `permute`) without moving values or invalidating handles |
| `make_handle<T>(args...)` | Allocate a stable mutable `std::shared_ptr<T>` (page-batched for small trivial `T`) |

See [`include/pyvec/pyvec.hpp`](include/pyvec/pyvec.hpp) for full per-method preconditions, storage transitions, and exception guarantees.

## Storage model and contracts

- **Lazy storage promotion.** A `PyVec` starts flat (`std::vector<T>`) and stays flat until handles are taken or written: inserts, removals and reorders edit the vector directly. Taking handles from a non-empty list promotes to direct paged storage; shared-handle writes, and slot reorders, removals or mid-sequence inserts on paged storage, promote to indirect slot storage. No operation demotes storage on its own; `clear()` keeps the current mode. `try_flatten()` moves the values back into flat storage once no handle outside the sequence remains, and a deep copy (`PyVec(const PyVec&)`) creates a fresh flat sequence.
- **Element requirements.** `T` must be addressable (`bool` is rejected at compile time) and either copy-constructible or nothrow move-constructible.
- **Lifetimes and invalidation.** Owning handles (`std::shared_ptr<T>`) survive all container mutations and container destruction. References, `flat_data()` pointers, and iterators (`iterator`, `const_iterator`, `shared_iterator`) borrow until the next structural mutation or storage promotion.
- **Normalized slices.** `Slice{start, count, step}` expects C++-normalized indices: `step != 0`, a negative `step` walks backward from `start`, an empty slice (`count == 0`) may start at `size()`, and every index visited by a nonempty slice must lie in `[0, size())`. Unit-step (`step == 1`) replacement may change the length; extended-slice (`step != 1`) replacement requires `count == slice.count`.
- **Memory retention.** A shared slice retains only the allocations containing selected elements; untouched pages are released as soon as the source drops its references. Multiple small trivially destructible elements (`sizeof(T) <= 64`) share a 4 KiB page until the last handle on that page exits.
- **Thread safety.** Concurrent mutation of a sequence, or concurrent access to a shared mutable element across threads, requires external synchronization. Releasing owning handles from another thread is safe.

## When to use something else

- **No external references to individual elements:** use `std::vector<T>` directly.
- **Guaranteed contiguous storage across all operations:** once promoted, `flat_data()` returns `nullptr` and the sequence does not demote back to flat storage.
- **Immediate per-element reclamation for small trivial types:** a live handle to one trivially destructible element with `sizeof(T) <= 64` retains its 4 KiB page until all handles on that page are released.
- **`bool` elements or throwing-move-only types:** rejected at compile time.
- **Automatic Python negative-index or slice clamping:** normalize Python indices and slices in the binding layer before calling pyvec.

## Develop and release

The presets use Ninja and require CMake 3.21+ and a C++20 compiler:

```sh
cmake --preset dev
cmake --build --preset dev
ctest --preset dev --no-tests=error
prek run --all-files
clice lint
```

Use `asan-ubsan` in place of `dev` to run AddressSanitizer and UndefinedBehaviorSanitizer with GCC or Clang.

### Benchmarks

Benchmarks use Google Benchmark (`pyvec_bench` for pure timing and `pyvec_bench_mem` for deterministic `operator new`/`delete` heap tracking) orchestrated by a Bun + TypeScript CLI that renders standalone light/dark SVG figures:

```sh
bun install
bun run bench compare HEAD --plan smoke        # paired AB/BA time + memory screen vs HEAD
bun run bench baselines                        # PyVec vs std::vector, std::deque, std::vector<shared_ptr>
bun run bench report bench/results/<run-dir>   # regenerate SVGs & Markdown offline
```

Pull requests touching `include/` or `bench/` run paired time and epoch-scoped heap-memory benchmarks against the PR merge-base on a single host in `.github/workflows/benchmark.yml` (carrying `std::vector<Note>` scan/sort anchors on the same runner). Same-repository PRs receive the `Benchmarks` Check Run, PR comment, and SVG charts; fork PRs run read-only after maintainer approval and write their full tables to the workflow run summary.

CI runs the test suite on Linux, macOS, and Windows, exercises `add_subdirectory()`, `FetchContent`, and `find_package()` consumers (including from a relocated CPack tarball built with CMake 3.21), runs `asan-ubsan`, and checks formatting and `clice lint`. Pushing a `vX.Y.Z` tag matching the CMake project version runs the full CI workflow and publishes the verified archive as a GitHub release asset.

## License

pyvec is licensed under the [MIT License](LICENSE).
