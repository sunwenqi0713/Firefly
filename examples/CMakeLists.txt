# 使用示例（随测试一起构建，复用 tests/support 的 proto 消息；关掉 BUILD_TESTING
# 只得到库，这正是 add_subdirectory 集成方想要的形态）。

add_executable(firefly_pubsub_example pubsub_chat.cpp)
target_link_libraries(firefly_pubsub_example PRIVATE firefly test_messages)

add_executable(firefly_rpc_example rpc_calculator.cpp)
target_link_libraries(firefly_rpc_example PRIVATE firefly test_messages)

add_executable(firefly_runtime_example runtime_domain.cpp)
target_link_libraries(firefly_runtime_example PRIVATE firefly test_messages)
