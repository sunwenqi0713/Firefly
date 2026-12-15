cmake_minimum_required(VERSION 3.16)
project(Firefly VERSION 0.1.0 LANGUAGES CXX)

# 子目录 CMakeLists 与辅助函数统一以此为路径基准。
set(FIREFLY_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}")
# 测试、示例、基准的可执行文件仍统一输出到构建根（build/<name>），
# 与脚本、文档里的调用路径保持一致。
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# ---------------------------------------------------------------------------
# 构建拆分契约（详见 docs/guides/build.md）
#   - firefly_core_objects：四 Core + 运行时 + 四角色接口 + IRegistry，零 NNG。
#   - firefly_memory_objects / firefly_nng_objects：两个互斥的默认注入后端。
#   - firefly_core：Core object + 内存后端，自包含且从不链接 NNG。
#   - firefly_nng：仅 NNG 后端 object（默认 ON 时构建）。
#   - firefly::firefly：Core object + 当前后端 object；ON=NNG，OFF=内存。
# FIREFLY_WITH_NNG=OFF 时不调用 find_package(nng)，不编译任何 NNG 源文件。
# ---------------------------------------------------------------------------
option(FIREFLY_WITH_NNG "Build the NNG transport and discovery backend" ON)
# 基准工具默认关闭：它们只在需要采基线时构建，不进普通消费者与安装包。
option(FIREFLY_BUILD_BENCHMARKS "Build throughput/latency benchmark tools" OFF)

# Protobuf 查找：CONFIG → MODULE 回退，以 protobuf::libprotobuf 为唯一成功判据。
# 与安装包配置共用 cmake/FireflyFindProtobuf.cmake，避免两处判定漂移。
include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/FireflyHelpers.cmake")
include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/FireflyFindProtobuf.cmake")
firefly_find_protobuf(FIREFLY_PROTOBUF_FOUND)
if(NOT FIREFLY_PROTOBUF_FOUND)
  message(FATAL_ERROR
      "Firefly: protobuf not found. Provide a CMake package (CONFIG) or a "
      "FindProtobuf-compatible installation (MODULE) exposing "
      "protobuf::libprotobuf.")
endif()
find_package(Threads REQUIRED)       # 提供 std::thread；Linux 上等价于 -pthread
if(FIREFLY_WITH_NNG)
  find_package(nng CONFIG REQUIRED)  # 仅 NNG 后端需要
  message(STATUS "Firefly: NNG backend ENABLED")
  set(FIREFLY_WITH_NNG_DEFINE 1)
else()
  message(STATUS "Firefly: NNG backend DISABLED (in-memory backend selected)")
  set(FIREFLY_WITH_NNG_DEFINE 0)
endif()

# ---------------- 公开头边界 ----------------
# 对外只暴露 include/：src/ 是构建内部布局，不属于消费方可见的 include 根。
# 测试与辅助程序确实需要内部头时显式链接 firefly_internal（测试特权），
# 这样"消费者只依赖 include/"是可检查的，而不是靠约定。
add_library(firefly_internal INTERFACE)
target_include_directories(firefly_internal INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src>)

# ---------------- Core object 集合：不得出现 <nng/...> 或 NNG 符号 ----------------
add_library(firefly_core_objects OBJECT
    src/runtime/init.cc
    src/runtime/instance.cc
    src/runtime/runtime.cc
    src/core/domain.cc
    src/core/instance_state.cc
    src/core/log.cc
    src/core/endpoint_id.cc
    src/core/writer_core.cc
    src/core/reader_core.cc
    src/core/service_core.cc
    src/core/client_core.cc
    src/core/node.cc)
target_include_directories(firefly_core_objects PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(firefly_core_objects PUBLIC
    protobuf::libprotobuf Threads::Threads)
target_compile_definitions(firefly_core_objects PUBLIC
    FIREFLY_WITH_NNG=${FIREFLY_WITH_NNG_DEFINE})

# ---------------- 后端 object：角色实现与默认注入分开 ----------------
# 角色 object 可被同一测试进程显式链接两次（内存 + NNG），默认注入 object
# 每个后端各一份，最终链接只能出现一份。
add_library(firefly_memory_role_objects OBJECT
    src/backends/memory/transport.cc
    src/backends/memory/registry.cc)
configure_firefly_object(firefly_memory_role_objects)

add_library(firefly_memory_injection_objects OBJECT
    src/backends/memory/injection.cc)
configure_firefly_object(firefly_memory_injection_objects)

if(FIREFLY_WITH_NNG)
  add_library(firefly_nng_role_objects OBJECT
      src/backends/nng/transport.cc
      src/backends/nng/registry.cc
      src/backends/nng/registry_wire.cc
      src/backends/nng/registry_reclaim.cc
      src/backends/nng/registry_campaign.cc)
  configure_firefly_object(firefly_nng_role_objects)
  target_link_libraries(firefly_nng_role_objects PUBLIC
      nng::nng protobuf::libprotobuf)

  add_library(firefly_nng_injection_objects OBJECT
      src/backends/nng/injection.cc)
  configure_firefly_object(firefly_nng_injection_objects)
  target_link_libraries(firefly_nng_injection_objects PUBLIC nng::nng)
endif()

# 源码/头文件均以 UTF-8 编写，避免 MSVC 按 GBK 解析中文注释
if(MSVC)
  set(FIREFLY_ALL_OBJECT_LIBS
      firefly_core_objects
      firefly_memory_role_objects
      firefly_memory_injection_objects)
  if(FIREFLY_WITH_NNG)
    list(APPEND FIREFLY_ALL_OBJECT_LIBS
         firefly_nng_role_objects firefly_nng_injection_objects)
  endif()
  foreach(objlib IN LISTS FIREFLY_ALL_OBJECT_LIBS)
    target_compile_options(${objlib} PUBLIC /utf-8 /EHsc)
  endforeach()
endif()

# ---------------- 可独立检查的 target ----------------
add_library(firefly_core STATIC
    $<TARGET_OBJECTS:firefly_core_objects>
    $<TARGET_OBJECTS:firefly_memory_role_objects>
    $<TARGET_OBJECTS:firefly_memory_injection_objects>)
target_include_directories(firefly_core PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>)
target_link_libraries(firefly_core PUBLIC protobuf::libprotobuf Threads::Threads)
# 目标接口自带 C++17 要求：消费者不必自己 set(CMAKE_CXX_STANDARD 17)。
target_compile_features(firefly_core PUBLIC cxx_std_17)
target_compile_definitions(firefly_core PUBLIC
    FIREFLY_WITH_NNG=${FIREFLY_WITH_NNG_DEFINE})
add_library(firefly::core ALIAS firefly_core)

if(FIREFLY_WITH_NNG)
  add_library(firefly_nng STATIC
      $<TARGET_OBJECTS:firefly_nng_role_objects>
      $<TARGET_OBJECTS:firefly_nng_injection_objects>)
  target_include_directories(firefly_nng PUBLIC
      $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
      $<INSTALL_INTERFACE:include>)
  target_link_libraries(firefly_nng PUBLIC
      nng::nng protobuf::libprotobuf Threads::Threads)
  target_compile_features(firefly_nng PUBLIC cxx_std_17)
  add_library(firefly::nng ALIAS firefly_nng)
  set(FIREFLY_BACKEND_OBJECTS
      $<TARGET_OBJECTS:firefly_nng_role_objects>
      $<TARGET_OBJECTS:firefly_nng_injection_objects>)
else()
  set(FIREFLY_BACKEND_OBJECTS
      $<TARGET_OBJECTS:firefly_memory_role_objects>
      $<TARGET_OBJECTS:firefly_memory_injection_objects>)
endif()

# ---------------- 默认聚合 target：Core + 当前后端 ----------------
add_library(firefly STATIC
    $<TARGET_OBJECTS:firefly_core_objects>
    ${FIREFLY_BACKEND_OBJECTS})
add_library(firefly::firefly ALIAS firefly)
target_include_directories(firefly PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>)
target_link_libraries(firefly PUBLIC protobuf::libprotobuf Threads::Threads)
target_compile_features(firefly PUBLIC cxx_std_17)
target_compile_definitions(firefly PUBLIC
    FIREFLY_WITH_NNG=${FIREFLY_WITH_NNG_DEFINE})
if(FIREFLY_WITH_NNG)
  target_link_libraries(firefly PUBLIC nng::nng)
endif()
if(MSVC)
  target_compile_options(firefly PUBLIC /utf-8 /EHsc)
  # 公共头含中文注释：三个对外 target 都要把 /utf-8 传给消费者。缺了它，
  # 中文代码页（936）会把 UTF-8 注释的尾字节当成前导字节，吞掉换行。
  foreach(_public_tgt IN ITEMS firefly_core firefly_nng)
    if(TARGET ${_public_tgt})
      target_compile_options(${_public_tgt} PUBLIC /utf-8)
    endif()
  endforeach()
endif()

firefly_assert_public_includes(firefly)
firefly_assert_public_includes(firefly_core)
firefly_assert_public_includes(firefly_nng)

# BUILD_TESTING 由 CTest 定义（默认 ON）。作为 add_subdirectory 的被集成方时，
# 上层常常把 BUILD_TESTING 关掉：此时不应再要求 protoc、不应生成测试与示例，
# 只产出库。协议生成的 test_messages 也一并只在开启测试时构造。
include(CTest)

# 测试与基准工具各自需要 protoc；两者都关时不要求安装 protoc。
# 查找放在根目录共用，子目录（tests/、benchmarks/）直接使用结果。
if(BUILD_TESTING OR FIREFLY_BUILD_BENCHMARKS)
  find_program(PROTOC_EXE protoc HINTS
      "${CMAKE_CURRENT_BINARY_DIR}/vcpkg_installed/x64-windows/tools/protobuf")
  if(NOT PROTOC_EXE)
    find_program(PROTOC_EXE NAMES protoc REQUIRED)
  endif()
  find_package(Python3 COMPONENTS Interpreter QUIET)
endif()

# 测试与示例：关掉 BUILD_TESTING 只得到库（add_subdirectory 集成方所需形态）。
if(BUILD_TESTING)
  add_subdirectory(tests)
  add_subdirectory(examples)
endif()

add_subdirectory(benchmarks)

# ---------------- 安装与包配置 ----------------
# 三个 target 各自自包含（firefly 聚合 / firefly_core 无 NNG / firefly_nng 仅
# 后端），消费方按需链接其中一个，不要同时链接 firefly 与 firefly_core：两者
# 都包含 Core object，会重复定义符号。
set(FIREFLY_INSTALL_TARGETS firefly firefly_core)
if(FIREFLY_WITH_NNG)
  list(APPEND FIREFLY_INSTALL_TARGETS firefly_nng)
endif()

install(TARGETS ${FIREFLY_INSTALL_TARGETS}
        EXPORT FireflyTargets
        ARCHIVE DESTINATION lib
        LIBRARY DESTINATION lib
        RUNTIME DESTINATION bin
        INCLUDES DESTINATION include)
install(DIRECTORY include/ DESTINATION include)
# 包配置在消费侧复用同一套 Protobuf 判定，不复制粘贴。
install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/cmake/FireflyFindProtobuf.cmake"
        DESTINATION lib/cmake/firefly)

install(EXPORT FireflyTargets
        FILE FireflyTargets.cmake
        NAMESPACE firefly::
        DESTINATION lib/cmake/firefly)

include(CMakePackageConfigHelpers)
set(FIREFLY_CONFIG_WITH_NNG ${FIREFLY_WITH_NNG})
configure_package_config_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/cmake/fireflyConfig.cmake.in"
    "${CMAKE_CURRENT_BINARY_DIR}/fireflyConfig.cmake"
    INSTALL_DESTINATION lib/cmake/firefly)
write_basic_package_version_file(
    "${CMAKE_CURRENT_BINARY_DIR}/fireflyConfigVersion.cmake"
    VERSION ${PROJECT_VERSION}
    COMPATIBILITY SameMajorVersion)
install(FILES
        "${CMAKE_CURRENT_BINARY_DIR}/fireflyConfig.cmake"
        "${CMAKE_CURRENT_BINARY_DIR}/fireflyConfigVersion.cmake"
        DESTINATION lib/cmake/firefly)
