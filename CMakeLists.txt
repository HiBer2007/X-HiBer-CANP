# -----------------------------------------------------------------------------
# X-HiBer-CANP —— CAN 之上的包协议：大包分片、乱序重组、丢帧续传、CRC 校验。
#
# 依赖：X-HiBer-Base、X-HiBer-CAN
# 用法：
#   add_subdirectory(submodules/X-HiBer-Base)
#   add_subdirectory(submodules/X-HiBer-CANP)
#   target_link_libraries(app PRIVATE xhiber_canp)
# -----------------------------------------------------------------------------
cmake_minimum_required(VERSION 3.20)

project(X-HiBer-CANP VERSION 0.1.0 LANGUAGES C CXX)

set(XH_CANP_LIB_TYPE "STATIC" CACHE STRING "xhiber_canp library type: STATIC or OBJECT")
set_property(CACHE XH_CANP_LIB_TYPE PROPERTY STRINGS STATIC OBJECT)

if(NOT XH_CANP_LIB_TYPE MATCHES "^(STATIC|OBJECT)$")
    message(FATAL_ERROR "X-HiBer-CANP: XH_CANP_LIB_TYPE must be STATIC or OBJECT")
endif()
set(XH_CANP_USE_CCM "OFF" CACHE BOOL "Enable X-HiBer-CCM accelerated buffers")
add_library(xhiber_canp ${XH_CANP_LIB_TYPE}
    ${CMAKE_CURRENT_SOURCE_DIR}/src/module/xh_canp.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/module/xh_canp_core.c
)

add_library(XH::canp ALIAS xhiber_canp)

target_include_directories(xhiber_canp PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)

target_link_libraries(xhiber_canp PUBLIC xhiber_base xhiber_base_os xhiber_can)

set_target_properties(xhiber_canp PROPERTIES
    C_STANDARD 23
    C_STANDARD_REQUIRED ON
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED ON
    POSITION_INDEPENDENT_CODE OFF
)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(xhiber_canp PRIVATE -Wall -Wextra)
endif()