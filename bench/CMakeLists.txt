include(FetchContent)

set(BENCHMARK_ENABLE_TESTING OFF CACHE BOOL "" FORCE)
set(BENCHMARK_ENABLE_GTEST_TESTS OFF CACHE BOOL "" FORCE)
set(BENCHMARK_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
set(BENCHMARK_ENABLE_DOXYGEN OFF CACHE BOOL "" FORCE)
set(BENCHMARK_INSTALL_DOCS OFF CACHE BOOL "" FORCE)
set(BENCHMARK_ENABLE_WERROR OFF CACHE BOOL "" FORCE)

FetchContent_Declare(
    googlebenchmark
    GIT_REPOSITORY https://github.com/google/benchmark.git
    GIT_TAG v1.9.1
    GIT_SHALLOW TRUE
)
FetchContent_MakeAvailable(googlebenchmark)

add_executable(pyvec_bench bench_pyvec.cpp)
target_link_libraries(pyvec_bench PRIVATE benchmark::benchmark pyvec::pyvec)

add_executable(pyvec_bench_mem bench_pyvec.cpp)
target_compile_definitions(pyvec_bench_mem PRIVATE PYVEC_BENCH_TRACK_MEMORY=1)
target_link_libraries(pyvec_bench_mem PRIVATE benchmark::benchmark pyvec::pyvec)
