# 行为契约、集成与单点语义测试（BUILD_TESTING=ON 时由根 CMakeLists add_subdirectory）。

# 零泄漏脚本化验收：公共头不得 include nng/*_impl.h/discovery
if(Python3_Interpreter_FOUND)
  add_test(NAME no_leak_check
           COMMAND ${Python3_EXECUTABLE} ${FIREFLY_SOURCE_DIR}/tools/check_no_leak.py
                   ${FIREFLY_SOURCE_DIR})
endif()

add_executable(firefly_header_check header_check.cpp)
target_link_libraries(firefly_header_check PRIVATE firefly)
add_test(NAME header_check COMMAND firefly_header_check)

# 端到端测试：先由 protoc 生成测试消息代码
set(TEST_MESSAGES_PROTO "${CMAKE_CURRENT_SOURCE_DIR}/support/test_messages.proto")
set(TEST_MESSAGES_OUT "${CMAKE_CURRENT_BINARY_DIR}/gen")

add_custom_command(
    OUTPUT ${TEST_MESSAGES_OUT}/test_messages.pb.cc
           ${TEST_MESSAGES_OUT}/test_messages.pb.h
    COMMAND ${CMAKE_COMMAND} -E make_directory ${TEST_MESSAGES_OUT}
    COMMAND ${PROTOC_EXE} -I ${CMAKE_CURRENT_SOURCE_DIR}/support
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
  add_firefly_test(firefly_discovery_test integration/discovery_test.cpp)
  use_firefly_internal(firefly_discovery_test)
  # 1.2 回归：数据端点由操作系统分配端口，发布地址必须可拨号。
  add_firefly_test(firefly_port_allocation_test
      integration/port_allocation_test.cpp)
  use_firefly_internal(firefly_port_allocation_test)
  # 2.2 回归：req0 不自动重发；慢服务超时不重复执行；服务重建后调用恢复。
  add_firefly_test(firefly_rpc_reconnect_test
      integration/rpc_reconnect_test.cpp)
  use_firefly_internal(firefly_rpc_reconnect_test)
endif()
# 2.2 G2 回归：注册、发现快照、就绪判定与连接选择使用同一后端规则。
add_firefly_test(firefly_backend_filter_test
    contract/backend_filter_test.cpp)
use_firefly_internal(firefly_backend_filter_test)
add_firefly_test(firefly_e2e_test integration/e2e_test.cpp)
add_firefly_test(firefly_reader_test integration/reader_test.cpp)
add_firefly_test(firefly_client_test integration/client_test.cpp)

# 阶段一验收：错误码 / Write 状态 / RPC 错误 / 空消息 / 旧 API
add_firefly_test(firefly_error_code_test error_code_test.cpp)
use_firefly_internal(firefly_error_code_test)
add_firefly_test(firefly_write_status_test write_status_test.cpp)
use_firefly_internal(firefly_write_status_test)
add_firefly_test(firefly_rpc_error_test rpc_error_test.cpp)
use_firefly_internal(firefly_rpc_error_test)
add_firefly_test(firefly_empty_message_test empty_message_test.cpp)
add_firefly_test(firefly_deprecated_compat_test deprecated_compat_test.cpp)

# 阶段二验收：关停 / 取消 / 查重 / 端点生命周期 / 回调契约
add_firefly_test(firefly_shutdown_test shutdown_test.cpp)
add_firefly_test(firefly_runtime_shutdown_test runtime_shutdown_test.cpp)
add_firefly_test(firefly_request_cancel_test request_cancel_test.cpp)
add_firefly_test(firefly_duplicate_test duplicate_test.cpp)
add_firefly_test(firefly_endpoint_lifecycle_test contract/endpoint_lifecycle_test.cpp)
add_firefly_test(firefly_callback_contract_test contract/callback_contract_test.cpp)

# 阶段三验收：上下文回调 / 统计 / fake 注入 / Clear 等待 / schema
add_firefly_test(firefly_callback_context_test callback_context_test.cpp)
add_firefly_test(firefly_stats_test stats_test.cpp)
add_firefly_test(firefly_fake_transport_test contract/fake_transport_test.cpp)
use_firefly_internal(firefly_fake_transport_test)
add_firefly_test(firefly_creation_failure_test contract/creation_failure_test.cpp)
use_firefly_internal(firefly_creation_failure_test)
add_firefly_test(firefly_clear_wait_test clear_wait_test.cpp)
add_firefly_test(firefly_message_traits_test message_traits_test.cpp)

# 审查回归 + 并发时序与发现记录契约
add_firefly_test(firefly_review_regression_test review_regression_test.cpp)
add_firefly_test(firefly_concurrency_contract_test contract/concurrency_contract_test.cpp)
add_firefly_test(firefly_registry_contract_test contract/registry_contract_test.cpp)
use_firefly_internal(firefly_registry_contract_test)

# RPC 时序：排队到期、提交点取消、关停唤醒在途 I/O（可控 Registry + 计数
# Requester，固定时序而不依赖真实服务端的 sleep 竞猜）。
add_firefly_test(firefly_rpc_timing_test contract/rpc_timing_test.cpp)
use_firefly_internal(firefly_rpc_timing_test)

# G1 回归：Follower 定期对账必须能移除漏掉注销广播的过期记录，且查询
# 失败时不得清空本地缓存。两个模式各自独立，进程内用临时端口，可并行。
if(FIREFLY_WITH_NNG)
  add_executable(firefly_follower_reconcile_test
      contract/follower_reconcile_test.cpp)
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
      contract/domain_isolation_test.cpp)
  target_link_libraries(firefly_domain_isolation_test PRIVATE firefly test_messages)
  use_firefly_internal(firefly_domain_isolation_test)
  add_test(NAME domain_isolation_test COMMAND firefly_domain_isolation_test)
endif()

# 共享后端契约：同一测试源分别用内存与 NNG 显式后端各跑一遍。
add_executable(firefly_backend_contract_test contract/backend_contract_test.cpp)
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
add_executable(firefly_message_size_test contract/message_size_test.cpp)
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
  add_executable(firefly_interop_helper integration/interop_helper.cpp)
  target_link_libraries(firefly_interop_helper PRIVATE firefly test_messages)
  use_firefly_internal(firefly_interop_helper)

  # 跨进程两组用例：每组独立发现地址，可并行运行，不共享 RESOURCE_LOCK。
  if(NOT Python3_Interpreter_FOUND)
    find_package(Python3 COMPONENTS Interpreter REQUIRED)
  endif()
  function(add_interop_pair name mode_a mode_b marker_a marker_b rep_port pub_port)
    add_test(NAME ${name}
             COMMAND ${Python3_EXECUTABLE}
                     ${CMAKE_CURRENT_SOURCE_DIR}/integration/run_interop_pair.py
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
                   ${CMAKE_CURRENT_SOURCE_DIR}/integration/run_interop_pair.py
                   $<TARGET_FILE:firefly_interop_helper>
                   domain_pub domain_sub DOMAIN_A_OK DOMAIN_B_OK DOMAIN_B_READY)
  set_tests_properties(cross_domain_pair PROPERTIES ENVIRONMENT
      "FIREFLY_DOMAIN_A_NAME=cross-domain-a;FIREFLY_DOMAIN_A_REP_URL=tcp://127.0.0.1:37523;FIREFLY_DOMAIN_A_PUB_URL=tcp://127.0.0.1:37524;FIREFLY_DOMAIN_B_NAME=cross-domain-b;FIREFLY_DOMAIN_B_REP_URL=tcp://127.0.0.1:37525;FIREFLY_DOMAIN_B_PUB_URL=tcp://127.0.0.1:37526")

  # ADR-0010 另一半：两个域被指到同一对端口时，后到者必须明确失败。两侧域名
  # 不同、地址相同（37527/37528）；owner 先起并占住端口，intruder 随后必须以
  # kInvalidConfig 失败且报出对方域名，owner 的记录与主实例身份都不受影响。
  add_test(NAME cross_domain_clash
           COMMAND ${Python3_EXECUTABLE}
                   ${CMAKE_CURRENT_SOURCE_DIR}/integration/run_interop_pair.py
                   $<TARGET_FILE:firefly_interop_helper>
                   domain_clash domain_hold DOMAIN_CLASH_OK DOMAIN_OWNER_OK
                   DOMAIN_OWNER_READY)
  set_tests_properties(cross_domain_clash PROPERTIES ENVIRONMENT
      "FIREFLY_DOMAIN_OWNER_NAME=cross-domain-owner;FIREFLY_DOMAIN_OWNER_REP_URL=tcp://127.0.0.1:37527;FIREFLY_DOMAIN_OWNER_PUB_URL=tcp://127.0.0.1:37528;FIREFLY_DOMAIN_INTRUDER_NAME=cross-domain-intruder;FIREFLY_DOMAIN_INTRUDER_REP_URL=tcp://127.0.0.1:37527;FIREFLY_DOMAIN_INTRUDER_PUB_URL=tcp://127.0.0.1:37528")

  # 2.1：主实例被强杀后，从实例应当接任并把发现服务恢复给新进程。
  # 三进程编排不适合 add_interop_pair，单独调用编排脚本。
  add_test(NAME cross_registry_failover
           COMMAND ${Python3_EXECUTABLE}
                   ${CMAKE_CURRENT_SOURCE_DIR}/integration/run_failover.py
                   $<TARGET_FILE:firefly_interop_helper>)
  set_tests_properties(cross_registry_failover PROPERTIES
      TIMEOUT 180
      ENVIRONMENT "FIREFLY_DISCOVERY_REP_URL=tcp://127.0.0.1:37515;FIREFLY_DISCOVERY_PUB_URL=tcp://127.0.0.1:37516")

  # 两个从实例同时竞选：端口独占应当只产生一个主实例，落败者留在从实例。
  add_test(NAME cross_registry_failover_race
           COMMAND ${Python3_EXECUTABLE}
                   ${CMAKE_CURRENT_SOURCE_DIR}/integration/run_failover.py
                   $<TARGET_FILE:firefly_interop_helper> 2)
  set_tests_properties(cross_registry_failover_race PROPERTIES
      TIMEOUT 180
      ENVIRONMENT "FIREFLY_DISCOVERY_REP_URL=tcp://127.0.0.1:37517;FIREFLY_DISCOVERY_PUB_URL=tcp://127.0.0.1:37518")

  # 新主实例是另一个进程（空表）时，从实例必须把自己的注册重发过去。
  add_test(NAME cross_registry_failover_resync
           COMMAND ${Python3_EXECUTABLE}
                   ${CMAKE_CURRENT_SOURCE_DIR}/integration/run_resync.py
                   $<TARGET_FILE:firefly_interop_helper>)
  set_tests_properties(cross_registry_failover_resync PROPERTIES
      TIMEOUT 180
      ENVIRONMENT "FIREFLY_DISCOVERY_REP_URL=tcp://127.0.0.1:37519;FIREFLY_DISCOVERY_PUB_URL=tcp://127.0.0.1:37520")

  # 2.1 阶段 B：登记方进程被强杀后，主实例应按 REP 连接归属回收其记录。
  add_test(NAME cross_registry_reclaim
           COMMAND ${Python3_EXECUTABLE}
                   ${CMAKE_CURRENT_SOURCE_DIR}/integration/run_reclaim.py
                   $<TARGET_FILE:firefly_interop_helper>)
  set_tests_properties(cross_registry_reclaim PROPERTIES
      TIMEOUT 180
      ENVIRONMENT "FIREFLY_DISCOVERY_REP_URL=tcp://127.0.0.1:37521;FIREFLY_DISCOVERY_PUB_URL=tcp://127.0.0.1:37522")
endif()

# 1.3 回归：POSIX 信号只触发异步信号安全的通知，由普通线程兑现关停。
if(NOT WIN32)
  add_firefly_test(firefly_signal_shutdown_test
      integration/signal_shutdown_test.cpp)
endif()

# 2.3 回归：NNG 传输层接收硬上限（超限帧在分配之前就被丢弃）与恢复。
if(FIREFLY_WITH_NNG)
  add_executable(firefly_receive_limit_test
      contract/receive_limit_test.cpp)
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
