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

add_executable(kv_test src/main.cpp)
target_link_libraries(kv_test PRIVATE Coyote)
