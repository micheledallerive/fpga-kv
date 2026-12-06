cmake_minimum_required(VERSION 3.16)
project(kv_cache)

set(FDEV_NAME v80 CACHE STRING "")
set(TLBL_S 12 CACHE STRING "")
set(N_CARD_AXI 2 CACHE STRING "")
set(BUILD_OPT 1 CACHE STRING "")

set(CYT_DIR ${CMAKE_SOURCE_DIR}/../submodules/Coyote/)
set(CMAKE_MODULE_PATH ${CMAKE_MODULE_PATH} ${CYT_DIR}/cmake)
find_package(CoyoteHW REQUIRED)

set(EN_MEM 1)
set(EN_STRM 1)
set(N_REGIONS 1)

validation_checks_hw()

load_apps(VFPGA_C0_0 "kv_cache")

create_hw()
