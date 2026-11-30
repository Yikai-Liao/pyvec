cmake_minimum_required(VERSION 3.21)
project(pyvec VERSION 0.2.0 LANGUAGES CXX)

option(PYVEC_BUILD_TESTS "Build pyvec tests" OFF)
option(PYVEC_BUILD_BENCHMARKS "Build pyvec benchmarks" OFF)
option(PYVEC_INSTALL "Install pyvec headers and CMake package" ${PROJECT_IS_TOP_LEVEL})

add_library(pyvec INTERFACE)
add_library(pyvec::pyvec ALIAS pyvec)
target_compile_features(pyvec INTERFACE cxx_std_20)
target_include_directories(pyvec INTERFACE "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>")

if(PYVEC_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()

if(PYVEC_BUILD_BENCHMARKS)
    add_subdirectory(bench)
endif()

if(PYVEC_INSTALL)
    include(cmake/install.cmake)
endif()
