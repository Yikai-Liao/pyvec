include(FetchContent)
FetchContent_Declare(
    nanobench
    GIT_REPOSITORY https://github.com/martinus/nanobench.git
    GIT_TAG v4.3.11
    GIT_SHALLOW TRUE
)
FetchContent_MakeAvailable(nanobench)

add_executable(pyvec_bench bench_pyvec.cpp)
target_link_libraries(pyvec_bench PRIVATE nanobench pyvec::pyvec)
