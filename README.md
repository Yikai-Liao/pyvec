# pyvec

pyvec is a header-only C++20 sequence for bindings that keep references to mutable elements. A sequence can adopt an existing vector in constant time. It keeps values contiguous until an operation needs owning handles or reorders the sequence through its indirect storage.

```cpp
#include <pyvec/pyvec.hpp>

int main() {
    auto values = pyvec::PyVec<int>::adopt({3, 1, 2});
    auto first = values.share(0);
    values.sort();
    values.push_back_shared(first);
    *first = 9;
    return values[2] == 9 && values[3] == 9 ? 0 : 1;
}
```

Value insertion and copying construct independent elements. `shallow_copy()`, `slice_shared()` and the shared insertion methods preserve aliases. Owning handles survive reorders, removals and sequence destruction. References and iterators borrow until the next structural change. Members such as `sort()` reorder slots. Generic algorithms that assign through value iterators change the values in those slots.

`flat_data()` returns a pointer only for flat storage and can return null for an empty list. A shared slice retains the allocations containing selected elements. For small trivially destructible values, multiple elements can share one page. Other elements are independently destroyed when their last owner exits. Element types must be addressable, copy constructible or nothrow move constructible. Access to a shared mutable element and any access during container mutation require external synchronization.

`Slice{start, count, step}` takes C++-normalized indices. A negative step walks backward from `start`. A unit-step replacement may change the length. Other replacements need one handle per selected index.

## Build and consume pyvec

pyvec requires CMake 3.21 and a C++20 compiler. Link `pyvec::pyvec` after adding the checkout with `add_subdirectory()` or `FetchContent_MakeAvailable()`. The 0.2 header and type names replace `<pyvec.hpp>` and `pycontainer::pyvec`. Normalize Python indexes and slices in the binding before calling pyvec.

To install the headers and CMake package, run the release preset and install into a prefix of your choice.

```sh
cmake --preset release
cmake --install build/release --prefix /path/to/prefix
```

Pass the prefix to the consumer with `CMAKE_PREFIX_PATH`.

```cmake
find_package(pyvec 0.2 CONFIG REQUIRED)
target_link_libraries(my_target PRIVATE pyvec::pyvec)
```

`PYVEC_INSTALL` defaults to on for stand-alone builds and off for embedded builds. `PYVEC_BUILD_TESTS` and `PYVEC_BUILD_BENCHMARKS` default to off. Enabling them adds Catch2 and nanobench, respectively. The presets use Ninja.

## Develop and release

```sh
cmake --preset dev
cmake --build --preset dev
ctest --preset dev --no-tests=error
prek run --all-files
clice lint
```

Use `asan-ubsan` in place of `dev` to run ASan and UBSan with GCC or Clang. Enable `PYVEC_BUILD_BENCHMARKS` to build `pyvec_bench`.

CI exercises the header archive through `find_package()` after extraction. A `vX.Y.Z` tag matching the CMake project version runs the same checks and publishes the verified archive as a GitHub release asset.

## License

pyvec is available under [MIT or Apache-2.0](LICENSE).
