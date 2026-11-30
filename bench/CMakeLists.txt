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

if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    target_compile_options(benchmark PRIVATE -Wno-unknown-warning-option -Wno-c2y-extensions)
endif()

# Align benchmark code layout in Release builds to reduce code-placement jitter
# across baseline/current rebuilds.
set(_pyvec_bench_align_flags)
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    list(APPEND _pyvec_bench_align_flags
        -falign-functions=64
        -falign-loops=64
        "SHELL:-mllvm -align-all-functions=6"
        "SHELL:-mllvm -align-all-nofallthru-blocks=6"
    )
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$")
        list(APPEND _pyvec_bench_align_flags -mbranches-within-32B-boundaries)
    endif()
elseif(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    list(APPEND _pyvec_bench_align_flags
        -falign-functions=64
        -falign-loops=64
        -falign-jumps=64
    )
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$")
        list(APPEND _pyvec_bench_align_flags -Wa,-mbranches-within-32B-boundaries)
    endif()
endif()

add_executable(pyvec_bench bench_pyvec.cpp)
target_link_libraries(pyvec_bench PRIVATE benchmark::benchmark pyvec::pyvec)
target_compile_options(pyvec_bench PRIVATE $<$<CONFIG:Release>:${_pyvec_bench_align_flags}>)

add_executable(pyvec_bench_mem bench_pyvec.cpp)
target_compile_definitions(pyvec_bench_mem PRIVATE PYVEC_BENCH_TRACK_MEMORY=1)
target_link_libraries(pyvec_bench_mem PRIVATE benchmark::benchmark pyvec::pyvec)
target_compile_options(pyvec_bench_mem PRIVATE $<$<CONFIG:Release>:${_pyvec_bench_align_flags}>)
