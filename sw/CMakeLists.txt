cmake_minimum_required(VERSION 3.16)
project(kv_cache_sw)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

option(EN_SIM "Build against the Coyote simulation library" OFF)

set(CYT_DIR ${CMAKE_SOURCE_DIR}/../submodules/Coyote)
if(EN_SIM)
    add_subdirectory(${CYT_DIR}/sim/sw ${CMAKE_BINARY_DIR}/coyote)
else()
    add_subdirectory(${CYT_DIR}/sw ${CMAKE_BINARY_DIR}/coyote)
endif()

add_executable(kv_example src/main.cpp)
target_include_directories(kv_example PRIVATE ${CMAKE_SOURCE_DIR}/include)
target_link_libraries(kv_example PRIVATE Coyote)

include(FetchContent)
FetchContent_Declare(googletest
  URL https://github.com/google/googletest/archive/refs/tags/v1.14.0.zip)
FetchContent_MakeAvailable(googletest)

add_executable(kv_cache_test test/kv_cache_test.cpp)
target_include_directories(kv_cache_test PRIVATE ${CMAKE_SOURCE_DIR}/include)
target_link_libraries(kv_cache_test PRIVATE Coyote gtest_main)
