include(FetchContent)
FetchContent_Declare(
    Catch2
    GIT_REPOSITORY https://github.com/catchorg/Catch2.git
    GIT_TAG v3.4.0
    GIT_SHALLOW TRUE
)
FetchContent_MakeAvailable(Catch2)

find_package(Threads REQUIRED)

add_executable(pyvec_test test_pyvec.cpp test_pinned.cpp)
target_link_libraries(pyvec_test PRIVATE Catch2::Catch2WithMain pyvec::pyvec Threads::Threads)
list(APPEND CMAKE_MODULE_PATH "${catch2_SOURCE_DIR}/extras")
include(Catch)
catch_discover_tests(pyvec_test)
