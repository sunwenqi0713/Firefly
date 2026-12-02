# Firefly 下游消费方（第一批 1.4 门禁）。
#
# 由 scripts/check_install.sh 驱动，覆盖两种接入方式与两个 target：
#   -DFIREFLY_CONSUME_MODE=package|subdirectory
#   -DFIREFLY_TARGET=firefly|core
#   -DFIREFLY_SOURCE_DIR=<Firefly 仓库根>（subdirectory 模式必填）
#
# 本工程刻意不写 CMAKE_CXX_STANDARD：C++17 必须由 Firefly 的 target 接口提供。
cmake_minimum_required(VERSION 3.21)
project(firefly_downstream LANGUAGES CXX)

set(FIREFLY_CONSUME_MODE "package" CACHE STRING "package or subdirectory")
set(FIREFLY_TARGET "firefly" CACHE STRING "firefly or core")
set(FIREFLY_SOURCE_DIR "" CACHE PATH "Firefly source root for subdirectory mode")

if(FIREFLY_CONSUME_MODE STREQUAL "subdirectory")
  if(NOT FIREFLY_SOURCE_DIR)
    message(FATAL_ERROR "subdirectory mode requires -DFIREFLY_SOURCE_DIR")
  endif()
  # 被集成方常见的做法：关掉上层测试，只取库。
  set(BUILD_TESTING OFF CACHE BOOL "" FORCE)
  add_subdirectory("${FIREFLY_SOURCE_DIR}" firefly-src EXCLUDE_FROM_ALL)
elseif(FIREFLY_CONSUME_MODE STREQUAL "package")
  find_package(firefly CONFIG REQUIRED)
else()
  message(FATAL_ERROR "unknown FIREFLY_CONSUME_MODE: ${FIREFLY_CONSUME_MODE}")
endif()

set(FIREFLY_TARGET_NAME "firefly::${FIREFLY_TARGET}")
if(NOT TARGET ${FIREFLY_TARGET_NAME})
  message(FATAL_ERROR "consumer target ${FIREFLY_TARGET_NAME} is not defined")
endif()

# 门禁：C++17 必须由 target 接口传播，而不是靠上层变量。
get_target_property(_firefly_features ${FIREFLY_TARGET_NAME}
                    INTERFACE_COMPILE_FEATURES)
if(NOT "cxx_std_17" IN_LIST _firefly_features)
  message(FATAL_ERROR
      "${FIREFLY_TARGET_NAME} does not publish cxx_std_17 in "
      "INTERFACE_COMPILE_FEATURES (got: ${_firefly_features})")
endif()

add_executable(firefly_downstream main.cpp)
target_link_libraries(firefly_downstream PRIVATE ${FIREFLY_TARGET_NAME})
