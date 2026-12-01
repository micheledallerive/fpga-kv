cmake_minimum_required(VERSION 3.16)
project(kv_cache_sw CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

option(EN_SIM "Build against the Coyote simulation library" OFF)

# Coyote: hardware or simulation library
set(CYT_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../submodules/Coyote)
if(EN_SIM)
  add_subdirectory(${CYT_DIR}/sim/sw ${CMAKE_BINARY_DIR}/coyote)
else()
  add_subdirectory(${CYT_DIR}/sw ${CMAKE_BINARY_DIR}/coyote)
endif()

# Header-only host library: kv_cache.hpp + Coyote
add_library(kv_cache INTERFACE)
target_include_directories(kv_cache INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(kv_cache INTERFACE Coyote)
if(EN_SIM)
  target_compile_definitions(kv_cache INTERFACE EN_SIM)
endif()

# Test and benchmark frameworks
include(FetchContent)
FetchContent_Declare(googletest
  URL https://github.com/google/googletest/archive/refs/tags/v1.14.0.zip)
FetchContent_Declare(benchmark
  URL https://github.com/google/benchmark/archive/refs/tags/v1.9.1.zip)
FetchContent_Declare(
  pybind11
  URL https://github.com/pybind/pybind11/archive/refs/tags/v2.13.6.zip
)
set(PYBIND11_FINDPYTHON ON)
set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
set(BENCHMARK_ENABLE_TESTING OFF CACHE BOOL "" FORCE)
set(BENCHMARK_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(googletest benchmark)
FetchContent_MakeAvailable(pybind11)

pybind11_add_module(kvcache py/kvcache.cpp)
add_custom_command(TARGET kvcache POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E env PYTHONPATH=$<TARGET_FILE_DIR:kvcache>
          ${Python_EXECUTABLE} -m pybind11_stubgen kvcache -o $<TARGET_FILE_DIR:kvcache>
  COMMENT "Generating kvcache.pyi"
  VERBATIM
)
target_link_libraries(kvcache PRIVATE kv_cache)

add_executable(kv_example src/main.cpp)
target_link_libraries(kv_example PRIVATE kv_cache)

add_executable(kv_cache_test test/kv_cache_test.cpp)
target_link_libraries(kv_cache_test PRIVATE kv_cache GTest::gtest_main)

add_executable(kv_cache_bench bench/main.cpp)
target_link_libraries(kv_cache_bench PRIVATE kv_cache benchmark::benchmark)

if (EN_ROCM)
  add_executable(kv_cache_p2p_bench bench/p2p.cpp)
  target_link_libraries(kv_cache_p2p_bench PRIVATE kv_cache benchmark::benchmark)
endif()

