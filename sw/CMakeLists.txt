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

find_package(PkgConfig REQUIRED)
pkg_check_modules(LIBBSD REQUIRED IMPORTED_TARGET libbsd)

# Header-only host library: kv_cache.hpp + Coyote
add_library(kv_cache INTERFACE)
target_include_directories(kv_cache INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(kv_cache INTERFACE Coyote PkgConfig::LIBBSD)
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

# Every <dir>/X.cpp becomes the executable <prefix>X, linked to kv_cache and
# to any extra libraries passed after the prefix
function(add_programs dir prefix)
  file(GLOB srcs CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/${dir}/*.cpp)
  if(NOT EN_ROCM)
    list(FILTER srcs EXCLUDE REGEX "/bench/p2p\\.cpp$")
  endif()
  foreach(src ${srcs})
    get_filename_component(name ${src} NAME_WE)
    add_executable(${prefix}${name} ${src})
    target_link_libraries(${prefix}${name} PRIVATE kv_cache ${ARGN})
  endforeach()
endfunction()

add_programs(src "")
add_programs(test "test-" GTest::gtest_main)
add_programs(bench "bench-" benchmark::benchmark)
