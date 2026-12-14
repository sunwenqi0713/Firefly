cmake_minimum_required(VERSION 3.16)
project(Firefly VERSION 0.1.0 LANGUAGES CXX)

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
function(configure_firefly_object target)
  target_include_directories(${target} PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/include
      ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_link_libraries(${target} PUBLIC Threads::Threads)
  target_compile_definitions(${target} PUBLIC
      FIREFLY_WITH_NNG=${FIREFLY_WITH_NNG_DEFINE})
endfunction()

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
      src/backends/nng/registry.cc)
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

# ---------------- 默认聚合 target：对外接口与阶段三一致 ----------------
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

# 公开边界自检：对外 target 的 INTERFACE include 只能是 include/。若日后有人
# 把 src/ 加回 PUBLIC，配置阶段直接失败，避免"消费者悄悄依赖私有布局"。
function(firefly_assert_public_includes target)
  if(NOT TARGET ${target})
    return()
  endif()
  get_target_property(_public_includes ${target}
                      INTERFACE_INCLUDE_DIRECTORIES)
  foreach(_dir IN LISTS _public_includes)
    string(FIND "${_dir}" "${CMAKE_CURRENT_SOURCE_DIR}/src" _src_pos)
    if(NOT _src_pos EQUAL -1)
      message(FATAL_ERROR
          "${target} 对外暴露了 ${CMAKE_CURRENT_SOURCE_DIR}/src；"
          "内部头路径只能经 firefly_internal 提供给测试")
    endif()
  endforeach()
endfunction()

firefly_assert_public_includes(firefly)
firefly_assert_public_includes(firefly_core)
firefly_assert_public_includes(firefly_nng)

# BUILD_TESTING 由 CTest 定义（默认 ON）。作为 add_subdirectory 的被集成方时，
# 上层常常把 BUILD_TESTING 关掉：此时不应再要求 protoc、不应生成测试与示例，
# 只产出库。协议生成的 test_messages 也一并只在开启测试时构造。
include(CTest)

# 测试与基准工具各自需要 protoc；两者都关时不要求安装 protoc。
# 查找放在两处共用，避免"测试能找到、基准找不到"的配置漂移。
if(BUILD_TESTING OR FIREFLY_BUILD_BENCHMARKS)
  find_program(PROTOC_EXE protoc HINTS
      "${CMAKE_CURRENT_BINARY_DIR}/vcpkg_installed/x64-windows/tools/protobuf")
  if(NOT PROTOC_EXE)
    find_program(PROTOC_EXE NAMES protoc REQUIRED)
  endif()
endif()

if(BUILD_TESTING)

# 零泄漏脚本化验收：公共头不得 include nng/*_impl.h/discovery
find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_Interpreter_FOUND)
  add_test(NAME no_leak_check
           COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/check_no_leak.py
                   ${CMAKE_CURRENT_SOURCE_DIR})
endif()

function(add_firefly_test name source)
  add_executable(${name} ${source})
  target_link_libraries(${name} PRIVATE firefly test_messages)
  string(REGEX REPLACE "^firefly_" "" testname "${name}")
  add_test(NAME ${testname} COMMAND ${name})
endfunction()

# 测试特权：确需包含 core/、backends/ 内部头的用例显式声明，消费者拿不到。
function(use_firefly_internal target)
  target_link_libraries(${target} PRIVATE firefly_internal)
endfunction()

add_executable(firefly_header_check tests/header_check.cpp)
target_link_libraries(firefly_header_check PRIVATE firefly)
add_test(NAME header_check COMMAND firefly_header_check)

# 端到端测试：先由 protoc 生成测试消息代码
set(TEST_MESSAGES_PROTO "${CMAKE_CURRENT_SOURCE_DIR}/tests/support/test_messages.proto")
set(TEST_MESSAGES_OUT "${CMAKE_CURRENT_BINARY_DIR}/tests/gen")

add_custom_command(
    OUTPUT ${TEST_MESSAGES_OUT}/test_messages.pb.cc
           ${TEST_MESSAGES_OUT}/test_messages.pb.h
    COMMAND ${CMAKE_COMMAND} -E make_directory ${TEST_MESSAGES_OUT}
    COMMAND ${PROTOC_EXE} -I ${CMAKE_CURRENT_SOURCE_DIR}/tests/support
            --cpp_out=${TEST_MESSAGES_OUT} ${TEST_MESSAGES_PROTO}
    DEPENDS ${TEST_MESSAGES_PROTO}
    COMMENT "Protoc generating test_messages"
    VERBATIM)

add_library(test_messages STATIC
    ${TEST_MESSAGES_OUT}/test_messages.pb.cc)
target_include_directories(test_messages PUBLIC ${TEST_MESSAGES_OUT})
target_link_libraries(test_messages PUBLIC protobuf::libprotobuf)

# 发现中心 / Reader / Service / Client 单元测试
if(FIREFLY_WITH_NNG)
  add_firefly_test(firefly_discovery_test tests/integration/discovery_test.cpp)
  use_firefly_internal(firefly_discovery_test)
  # 1.2 回归：数据端点由操作系统分配端口，发布地址必须可拨号。
  add_firefly_test(firefly_port_allocation_test
      tests/integration/port_allocation_test.cpp)
  use_firefly_internal(firefly_port_allocation_test)
  # 2.2 回归：req0 不自动重发；慢服务超时不重复执行；服务重建后调用恢复。
  add_firefly_test(firefly_rpc_reconnect_test
      tests/integration/rpc_reconnect_test.cpp)
  use_firefly_internal(firefly_rpc_reconnect_test)
endif()
# 2.2 G2 回归：注册、发现快照、就绪判定与连接选择使用同一后端规则。
add_firefly_test(firefly_backend_filter_test
    tests/contract/backend_filter_test.cpp)
use_firefly_internal(firefly_backend_filter_test)
add_firefly_test(firefly_e2e_test tests/integration/e2e_test.cpp)
add_firefly_test(firefly_reader_test tests/integration/reader_test.cpp)
add_firefly_test(firefly_client_test tests/integration/client_test.cpp)

# 阶段一验收：错误码 / Write 状态 / RPC 错误 / 空消息 / 旧 API
add_firefly_test(firefly_error_code_test tests/error_code_test.cpp)
use_firefly_internal(firefly_error_code_test)
add_firefly_test(firefly_write_status_test tests/write_status_test.cpp)
use_firefly_internal(firefly_write_status_test)
add_firefly_test(firefly_rpc_error_test tests/rpc_error_test.cpp)
use_firefly_internal(firefly_rpc_error_test)
add_firefly_test(firefly_empty_message_test tests/empty_message_test.cpp)
add_firefly_test(firefly_deprecated_compat_test tests/deprecated_compat_test.cpp)

# 阶段二验收：关停 / 取消 / 查重 / 端点生命周期 / 回调契约
add_firefly_test(firefly_shutdown_test tests/shutdown_test.cpp)
add_firefly_test(firefly_runtime_shutdown_test tests/runtime_shutdown_test.cpp)
add_firefly_test(firefly_request_cancel_test tests/request_cancel_test.cpp)
add_firefly_test(firefly_duplicate_test tests/duplicate_test.cpp)
add_firefly_test(firefly_endpoint_lifecycle_test tests/endpoint_lifecycle_test.cpp)
add_firefly_test(firefly_callback_contract_test tests/callback_contract_test.cpp)

# 阶段三验收：上下文回调 / 统计 / fake 注入 / Clear 等待 / schema
add_firefly_test(firefly_callback_context_test tests/callback_context_test.cpp)
add_firefly_test(firefly_stats_test tests/stats_test.cpp)
add_firefly_test(firefly_fake_transport_test tests/contract/fake_transport_test.cpp)
use_firefly_internal(firefly_fake_transport_test)
add_firefly_test(firefly_creation_failure_test tests/contract/creation_failure_test.cpp)
use_firefly_internal(firefly_creation_failure_test)
add_firefly_test(firefly_clear_wait_test tests/clear_wait_test.cpp)
add_firefly_test(firefly_message_traits_test tests/message_traits_test.cpp)

# 审查回归 + 并发时序与发现记录契约
add_firefly_test(firefly_review_regression_test tests/review_regression_test.cpp)
add_firefly_test(firefly_concurrency_contract_test tests/contract/concurrency_contract_test.cpp)
add_firefly_test(firefly_registry_contract_test tests/contract/registry_contract_test.cpp)
use_firefly_internal(firefly_registry_contract_test)

# RPC 时序：排队到期、提交点取消、关停唤醒在途 I/O（可控 Registry + 计数
# Requester，固定时序而不依赖真实服务端的 sleep 竞猜）。
add_firefly_test(firefly_rpc_timing_test tests/contract/rpc_timing_test.cpp)
use_firefly_internal(firefly_rpc_timing_test)

# G1 回归：Follower 定期对账必须能移除漏掉注销广播的过期记录，且查询
# 失败时不得清空本地缓存。两个模式各自独立，进程内用临时端口，可并行。
if(FIREFLY_WITH_NNG)
  add_executable(firefly_follower_reconcile_test
      tests/contract/follower_reconcile_test.cpp)
  target_link_libraries(firefly_follower_reconcile_test
      PRIVATE firefly test_messages)
  use_firefly_internal(firefly_follower_reconcile_test)
  add_test(NAME follower_reconcile_delete
           COMMAND firefly_follower_reconcile_test delete)
  add_test(NAME follower_reconcile_query_fail
           COMMAND firefly_follower_reconcile_test query-fail)
  # P1 回归：广播字段转义（名称含 '|' 与 '\' 时不得切错位、不得让发现线程抛异常）。
  add_test(NAME follower_reconcile_escaped_name
           COMMAND firefly_follower_reconcile_test escaped-name)
  # G3 回归：发现查询按调用方 deadline 超时，不等到发现层默认的 500ms。
  add_test(NAME follower_query_budget
           COMMAND firefly_follower_reconcile_test query-budget)

  # 域隔离：两个命名域同进程互不可见，端口碰撞与无声明请求显式失败。
  add_executable(firefly_domain_isolation_test
      tests/contract/domain_isolation_test.cpp)
  target_link_libraries(firefly_domain_isolation_test PRIVATE firefly test_messages)
  use_firefly_internal(firefly_domain_isolation_test)
  add_test(NAME domain_isolation_test COMMAND firefly_domain_isolation_test)
endif()

# 共享后端契约：同一测试源分别用内存与 NNG 显式后端各跑一遍。
add_executable(firefly_backend_contract_test tests/contract/backend_contract_test.cpp)
target_link_libraries(firefly_backend_contract_test PRIVATE firefly test_messages)
use_firefly_internal(firefly_backend_contract_test)
if(FIREFLY_WITH_NNG)
  # 默认聚合库含 NNG 注入；这里补上内存角色 object（不含注入）避免符号重复。
  target_link_libraries(firefly_backend_contract_test PRIVATE
      firefly_memory_role_objects)
  add_test(NAME backend_contract_memory
           COMMAND firefly_backend_contract_test memory)
  add_test(NAME backend_contract_nng
           COMMAND firefly_backend_contract_test nng)
  set_tests_properties(backend_contract_nng PROPERTIES
      RESOURCE_LOCK firefly_registry_port
      ENVIRONMENT "FIREFLY_DISCOVERY_REP_URL=tcp://127.0.0.1:37401;FIREFLY_DISCOVERY_PUB_URL=tcp://127.0.0.1:37402")
else()
  add_test(NAME backend_contract_memory
           COMMAND firefly_backend_contract_test memory)
endif()

# 2.3 回归：应用层尺寸上限（同一份源在两个后端各跑一遍）。
add_executable(firefly_message_size_test tests/contract/message_size_test.cpp)
target_link_libraries(firefly_message_size_test PRIVATE firefly test_messages)
use_firefly_internal(firefly_message_size_test)
if(FIREFLY_WITH_NNG)
  # 默认聚合库含 NNG 注入；补内存角色 object 才能在同一次运行里造内存后端。
  target_link_libraries(firefly_message_size_test PRIVATE
      firefly_memory_role_objects)
  add_test(NAME message_size_memory COMMAND firefly_message_size_test memory)
  add_test(NAME message_size_nng COMMAND firefly_message_size_test nng)
  set_tests_properties(message_size_nng PROPERTIES
      RESOURCE_LOCK firefly_registry_port
      ENVIRONMENT "FIREFLY_DISCOVERY_REP_URL=tcp://127.0.0.1:37411;FIREFLY_DISCOVERY_PUB_URL=tcp://127.0.0.1:37412")
else()
  add_test(NAME message_size_memory COMMAND firefly_message_size_test memory)
endif()

# 旧版 raw-NNG 进程与新版公开 API 进程的线兼容辅助程序（仅 NNG 后端）
if(FIREFLY_WITH_NNG)
  add_executable(firefly_interop_helper tests/integration/interop_helper.cpp)
  target_link_libraries(firefly_interop_helper PRIVATE firefly test_messages)
  use_firefly_internal(firefly_interop_helper)

  # 跨进程两组用例：每组独立发现地址，可并行运行，不共享 RESOURCE_LOCK。
  if(NOT Python3_Interpreter_FOUND)
    find_package(Python3 COMPONENTS Interpreter REQUIRED)
  endif()
  function(add_interop_pair name mode_a mode_b marker_a marker_b rep_port pub_port)
    add_test(NAME ${name}
             COMMAND ${Python3_EXECUTABLE}
                     ${CMAKE_CURRENT_SOURCE_DIR}/tests/integration/run_interop_pair.py
                     $<TARGET_FILE:firefly_interop_helper>
                     ${mode_a} ${mode_b} ${marker_a} ${marker_b} ${ARGN})
    set_tests_properties(${name} PROPERTIES ENVIRONMENT
        "FIREFLY_DISCOVERY_REP_URL=tcp://127.0.0.1:${rep_port};FIREFLY_DISCOVERY_PUB_URL=tcp://127.0.0.1:${pub_port}")
  endfunction()
  # mode_b 先启动并打印 READY 后才启动 mode_a；mode_b 因而稳定成为发现主实例。
  add_interop_pair(cross_pubsub_legacy_to_new
      legacy_pub new_sub LEGACY_PUB_OK NEW_SUB_OK 37501 37502 NEW_SUB_READY)
  add_interop_pair(cross_pubsub_new_to_legacy
      legacy_sub new_pub LEGACY_SUB_OK NEW_PUB_OK 37503 37504 NEW_PUB_READY)
  add_interop_pair(cross_rpc_legacy_to_new
      new_req legacy_rep NEW_REQ_OK LEGACY_REP_OK 37505 37506 LEGACY_REP_READY)
  add_interop_pair(cross_rpc_new_to_legacy
      legacy_req new_rep LEGACY_REQ_OK NEW_REP_OK 37507 37508 NEW_REP_READY)
  # 三项 P1 回归：旧注册协议、Follower 初始快照、Writer 先启 Reader 后启。
  add_interop_pair(cross_registry_legacy_follower_new_primary
      legacy_reg_client new_reg_primary LEGACY_REG_OK NEW_REG_PRIMARY_OK
      37509 37510 NEW_REG_PRIMARY_READY)
  add_interop_pair(cross_registry_new_follower_legacy_primary
      new_reg_follower legacy_reg_primary NEW_REG_FOLLOWER_OK LEGACY_REG_PRIMARY_OK
      37511 37512 LEGACY_REG_PRIMARY_READY)
  add_interop_pair(cross_pubsub_writer_first_reader_late
      new_sub_late new_pub_first NEW_SUB_LATE_OK NEW_PUB_FIRST_OK
      37513 37514 NEW_PUB_FIRST_READY)

  # ADR-0010：两进程不同域、同一通道名，互不发现。两侧各用一个命名域与自己的
  # 发现地址（同一用例里两对端口），B 侧一帧都不该收到——这是"记录隔离"之外
  # 的数据面举证。B 先起（打印 READY）再起 A，B 因此成为自己域的主实例。
  add_test(NAME cross_domain_pair
           COMMAND ${Python3_EXECUTABLE}
                   ${CMAKE_CURRENT_SOURCE_DIR}/tests/integration/run_interop_pair.py
                   $<TARGET_FILE:firefly_interop_helper>
                   domain_pub domain_sub DOMAIN_A_OK DOMAIN_B_OK DOMAIN_B_READY)
  set_tests_properties(cross_domain_pair PROPERTIES ENVIRONMENT
      "FIREFLY_DOMAIN_A_NAME=cross-domain-a;FIREFLY_DOMAIN_A_REP_URL=tcp://127.0.0.1:37523;FIREFLY_DOMAIN_A_PUB_URL=tcp://127.0.0.1:37524;FIREFLY_DOMAIN_B_NAME=cross-domain-b;FIREFLY_DOMAIN_B_REP_URL=tcp://127.0.0.1:37525;FIREFLY_DOMAIN_B_PUB_URL=tcp://127.0.0.1:37526")

  # ADR-0010 另一半：两个域被指到同一对端口时，后到者必须明确失败。两侧域名
  # 不同、地址相同（37527/37528）；owner 先起并占住端口，intruder 随后必须以
  # kInvalidConfig 失败且报出对方域名，owner 的记录与主实例身份都不受影响。
  add_test(NAME cross_domain_clash
           COMMAND ${Python3_EXECUTABLE}
                   ${CMAKE_CURRENT_SOURCE_DIR}/tests/integration/run_interop_pair.py
                   $<TARGET_FILE:firefly_interop_helper>
                   domain_clash domain_hold DOMAIN_CLASH_OK DOMAIN_OWNER_OK
                   DOMAIN_OWNER_READY)
  set_tests_properties(cross_domain_clash PROPERTIES ENVIRONMENT
      "FIREFLY_DOMAIN_OWNER_NAME=cross-domain-owner;FIREFLY_DOMAIN_OWNER_REP_URL=tcp://127.0.0.1:37527;FIREFLY_DOMAIN_OWNER_PUB_URL=tcp://127.0.0.1:37528;FIREFLY_DOMAIN_INTRUDER_NAME=cross-domain-intruder;FIREFLY_DOMAIN_INTRUDER_REP_URL=tcp://127.0.0.1:37527;FIREFLY_DOMAIN_INTRUDER_PUB_URL=tcp://127.0.0.1:37528")

  # 2.1：主实例被强杀后，从实例应当接任并把发现服务恢复给新进程。
  # 三进程编排不适合 add_interop_pair，单独调用编排脚本。
  add_test(NAME cross_registry_failover
           COMMAND ${Python3_EXECUTABLE}
                   ${CMAKE_CURRENT_SOURCE_DIR}/tests/integration/run_failover.py
                   $<TARGET_FILE:firefly_interop_helper>)
  set_tests_properties(cross_registry_failover PROPERTIES
      TIMEOUT 180
      ENVIRONMENT "FIREFLY_DISCOVERY_REP_URL=tcp://127.0.0.1:37515;FIREFLY_DISCOVERY_PUB_URL=tcp://127.0.0.1:37516")

  # 两个从实例同时竞选：端口独占应当只产生一个主实例，落败者留在从实例。
  add_test(NAME cross_registry_failover_race
           COMMAND ${Python3_EXECUTABLE}
                   ${CMAKE_CURRENT_SOURCE_DIR}/tests/integration/run_failover.py
                   $<TARGET_FILE:firefly_interop_helper> 2)
  set_tests_properties(cross_registry_failover_race PROPERTIES
      TIMEOUT 180
      ENVIRONMENT "FIREFLY_DISCOVERY_REP_URL=tcp://127.0.0.1:37517;FIREFLY_DISCOVERY_PUB_URL=tcp://127.0.0.1:37518")

  # 新主实例是另一个进程（空表）时，从实例必须把自己的注册重发过去。
  add_test(NAME cross_registry_failover_resync
           COMMAND ${Python3_EXECUTABLE}
                   ${CMAKE_CURRENT_SOURCE_DIR}/tests/integration/run_resync.py
                   $<TARGET_FILE:firefly_interop_helper>)
  set_tests_properties(cross_registry_failover_resync PROPERTIES
      TIMEOUT 180
      ENVIRONMENT "FIREFLY_DISCOVERY_REP_URL=tcp://127.0.0.1:37519;FIREFLY_DISCOVERY_PUB_URL=tcp://127.0.0.1:37520")

  # 2.1 阶段 B：登记方进程被强杀后，主实例应按 REP 连接归属回收其记录。
  add_test(NAME cross_registry_reclaim
           COMMAND ${Python3_EXECUTABLE}
                   ${CMAKE_CURRENT_SOURCE_DIR}/tests/integration/run_reclaim.py
                   $<TARGET_FILE:firefly_interop_helper>)
  set_tests_properties(cross_registry_reclaim PROPERTIES
      TIMEOUT 180
      ENVIRONMENT "FIREFLY_DISCOVERY_REP_URL=tcp://127.0.0.1:37521;FIREFLY_DISCOVERY_PUB_URL=tcp://127.0.0.1:37522")
endif()

# 1.3 回归：POSIX 信号只触发异步信号安全的通知，由普通线程兑现关停。
if(NOT WIN32)
  add_firefly_test(firefly_signal_shutdown_test
      tests/integration/signal_shutdown_test.cpp)
endif()

# 2.3 回归：NNG 传输层接收硬上限（超限帧在分配之前就被丢弃）与恢复。
if(FIREFLY_WITH_NNG)
  add_executable(firefly_receive_limit_test
      tests/contract/receive_limit_test.cpp)
  target_link_libraries(firefly_receive_limit_test PRIVATE firefly test_messages)
  use_firefly_internal(firefly_receive_limit_test)
  add_test(NAME receive_limit_test COMMAND firefly_receive_limit_test)
  set_tests_properties(receive_limit_test PROPERTIES
      RESOURCE_LOCK firefly_registry_port
      ENVIRONMENT "FIREFLY_DISCOVERY_REP_URL=tcp://127.0.0.1:37413;FIREFLY_DISCOVERY_PUB_URL=tcp://127.0.0.1:37414")
endif()

# 端口隔离：所有依赖注册中心的测试共享同一 RESOURCE_LOCK。
set(FIREFLY_PORT_LOCK_TESTS
    e2e_test reader_test client_test
    error_code_test write_status_test rpc_error_test empty_message_test
    deprecated_compat_test shutdown_test request_cancel_test duplicate_test
    endpoint_lifecycle_test callback_contract_test callback_context_test
    stats_test fake_transport_test creation_failure_test clear_wait_test review_regression_test
    concurrency_contract_test registry_contract_test backend_filter_test
    runtime_shutdown_test)
if(FIREFLY_WITH_NNG)
  list(APPEND FIREFLY_PORT_LOCK_TESTS discovery_test port_allocation_test
      rpc_reconnect_test domain_isolation_test)
endif()
if(NOT WIN32)
  list(APPEND FIREFLY_PORT_LOCK_TESTS signal_shutdown_test)
endif()
set_tests_properties(${FIREFLY_PORT_LOCK_TESTS}
    PROPERTIES RESOURCE_LOCK firefly_registry_port)

# ---------------- 使用示例 ----------------
# 示例复用 tests/support 的 proto 消息，因此与测试一起构建；关掉 BUILD_TESTING
# 只得到库，这正是 add_subdirectory 集成方想要的形态。
add_executable(firefly_pubsub_example examples/pubsub_chat.cpp)
target_link_libraries(firefly_pubsub_example PRIVATE firefly test_messages)

add_executable(firefly_rpc_example examples/rpc_calculator.cpp)
target_link_libraries(firefly_rpc_example PRIVATE firefly test_messages)

add_executable(firefly_runtime_example examples/runtime_domain.cpp)
target_link_libraries(firefly_runtime_example PRIVATE firefly test_messages)

endif()  # BUILD_TESTING

# ---------------- 基准工具（FIREFLY_BUILD_BENCHMARKS=ON） ----------------
# 3.1 的性能基线：工具用独立 proto，避免"开基准就必须开测试"。
# 每个工具输出一行 JSON（含环境元数据），参数扫描与汇总交给脚本，
# 这样单次运行可复现，换阈值也不用改 C++。
if(FIREFLY_BUILD_BENCHMARKS)
  execute_process(COMMAND git rev-parse --short HEAD
      WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
      OUTPUT_VARIABLE FIREFLY_GIT_COMMIT
      OUTPUT_STRIP_TRAILING_WHITESPACE
      ERROR_QUIET)
  if(NOT FIREFLY_GIT_COMMIT)
    set(FIREFLY_GIT_COMMIT "unknown")
  endif()

  set(BENCH_MESSAGES_PROTO "${CMAKE_CURRENT_SOURCE_DIR}/benchmarks/bench_messages.proto")
  set(BENCH_MESSAGES_OUT "${CMAKE_CURRENT_BINARY_DIR}/benchmarks/gen")
  add_custom_command(
      OUTPUT ${BENCH_MESSAGES_OUT}/bench_messages.pb.cc
             ${BENCH_MESSAGES_OUT}/bench_messages.pb.h
      COMMAND ${CMAKE_COMMAND} -E make_directory ${BENCH_MESSAGES_OUT}
      COMMAND ${PROTOC_EXE} -I ${CMAKE_CURRENT_SOURCE_DIR}/benchmarks
              --cpp_out=${BENCH_MESSAGES_OUT} ${BENCH_MESSAGES_PROTO}
      DEPENDS ${BENCH_MESSAGES_PROTO}
      COMMENT "Protoc generating bench_messages"
      VERBATIM)

  add_library(bench_messages STATIC ${BENCH_MESSAGES_OUT}/bench_messages.pb.cc)
  target_include_directories(bench_messages PUBLIC ${BENCH_MESSAGES_OUT})
  target_link_libraries(bench_messages PUBLIC protobuf::libprotobuf)

  add_library(bench_support STATIC benchmarks/bench_support.cc)
  target_include_directories(bench_support PUBLIC
      ${CMAKE_CURRENT_SOURCE_DIR}/benchmarks)
  target_link_libraries(bench_support PUBLIC firefly protobuf::libprotobuf)
  target_compile_definitions(bench_support PRIVATE
      FIREFLY_BENCH_BUILD_TYPE="${CMAKE_BUILD_TYPE}"
      FIREFLY_BENCH_VERSION="${PROJECT_VERSION}"
      FIREFLY_BENCH_COMMIT="${FIREFLY_GIT_COMMIT}")
  if(WIN32)
    # GetProcessMemoryInfo/GetProcessTimes：psapi 不在默认链接集里。
    target_link_libraries(bench_support PUBLIC psapi)
  endif()

  add_executable(firefly_bench_pubsub benchmarks/bench_pubsub.cpp)
  target_link_libraries(firefly_bench_pubsub PRIVATE
      firefly bench_messages bench_support)

  add_executable(firefly_bench_rpc benchmarks/bench_rpc.cpp)
  target_link_libraries(firefly_bench_rpc PRIVATE
      firefly bench_messages bench_support)

  add_executable(firefly_bench_scaling benchmarks/bench_scaling.cpp)
  target_link_libraries(firefly_bench_scaling PRIVATE
      firefly bench_messages bench_support)

  add_executable(firefly_bench_soak benchmarks/bench_soak.cpp)
  target_link_libraries(firefly_bench_soak PRIVATE
      firefly bench_messages bench_support)

  if(MSVC)
    foreach(_bench_tgt IN ITEMS bench_messages bench_support firefly_bench_pubsub
                               firefly_bench_rpc firefly_bench_scaling
                               firefly_bench_soak)
      target_compile_options(${_bench_tgt} PRIVATE /utf-8 /EHsc)
    endforeach()
  endif()

  # 结构 smoke 进 CTest：只有在测试与基准都打开时才注册，避免默认构建多一条
  # 需要额外二进制的用例。
  if(BUILD_TESTING AND Python3_Interpreter_FOUND)
    add_test(NAME bench_smoke
             COMMAND ${Python3_EXECUTABLE}
                     ${CMAKE_CURRENT_SOURCE_DIR}/scripts/bench_smoke.py
                     $<TARGET_FILE:firefly_bench_pubsub>
                     $<TARGET_FILE:firefly_bench_rpc>
                     $<TARGET_FILE:firefly_bench_scaling>
                     $<TARGET_FILE:firefly_bench_soak>)
    set_tests_properties(bench_smoke PROPERTIES
        TIMEOUT 180
        RUN_SERIAL TRUE
        RESOURCE_LOCK firefly_registry_port)
  endif()
endif()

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
