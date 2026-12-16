# 基准工具（FIREFLY_BUILD_BENCHMARKS=ON 时由根 CMakeLists add_subdirectory）。
# 工具用独立 proto，避免"开基准就必须开测试"；每个工具输出一行 JSON（含环境
# 元数据），参数扫描与汇总交给脚本，这样单次运行可复现，换阈值也不用改 C++。
if(FIREFLY_BUILD_BENCHMARKS)
  execute_process(COMMAND git rev-parse --short HEAD
      WORKING_DIRECTORY ${FIREFLY_SOURCE_DIR}
      OUTPUT_VARIABLE FIREFLY_GIT_COMMIT
      OUTPUT_STRIP_TRAILING_WHITESPACE
      ERROR_QUIET)
  if(NOT FIREFLY_GIT_COMMIT)
    set(FIREFLY_GIT_COMMIT "unknown")
  endif()

  set(BENCH_MESSAGES_PROTO "${CMAKE_CURRENT_SOURCE_DIR}/bench_messages.proto")
  set(BENCH_MESSAGES_OUT "${CMAKE_CURRENT_BINARY_DIR}/gen")
  add_custom_command(
      OUTPUT ${BENCH_MESSAGES_OUT}/bench_messages.pb.cc
             ${BENCH_MESSAGES_OUT}/bench_messages.pb.h
      COMMAND ${CMAKE_COMMAND} -E make_directory ${BENCH_MESSAGES_OUT}
      COMMAND ${PROTOC_EXE} -I ${CMAKE_CURRENT_SOURCE_DIR}
              --cpp_out=${BENCH_MESSAGES_OUT} ${BENCH_MESSAGES_PROTO}
      DEPENDS ${BENCH_MESSAGES_PROTO}
      COMMENT "Protoc generating bench_messages"
      VERBATIM)

  add_library(bench_messages STATIC ${BENCH_MESSAGES_OUT}/bench_messages.pb.cc)
  target_include_directories(bench_messages PUBLIC ${BENCH_MESSAGES_OUT})
  target_link_libraries(bench_messages PUBLIC protobuf::libprotobuf)

  add_library(bench_support STATIC bench_support.cc)
  target_include_directories(bench_support PUBLIC
      ${CMAKE_CURRENT_SOURCE_DIR})
  target_link_libraries(bench_support PUBLIC firefly protobuf::libprotobuf)
  target_compile_definitions(bench_support PRIVATE
      FIREFLY_BENCH_BUILD_TYPE="${CMAKE_BUILD_TYPE}"
      FIREFLY_BENCH_VERSION="${PROJECT_VERSION}"
      FIREFLY_BENCH_COMMIT="${FIREFLY_GIT_COMMIT}")
  if(WIN32)
    # GetProcessMemoryInfo/GetProcessTimes：psapi 不在默认链接集里。
    target_link_libraries(bench_support PUBLIC psapi)
  endif()

  add_executable(firefly_bench_pubsub bench_pubsub.cpp)
  target_link_libraries(firefly_bench_pubsub PRIVATE
      firefly bench_messages bench_support)

  add_executable(firefly_bench_rpc bench_rpc.cpp)
  target_link_libraries(firefly_bench_rpc PRIVATE
      firefly bench_messages bench_support)

  add_executable(firefly_bench_scaling bench_scaling.cpp)
  target_link_libraries(firefly_bench_scaling PRIVATE
      firefly bench_messages bench_support)

  add_executable(firefly_bench_soak bench_soak.cpp)
  target_link_libraries(firefly_bench_soak PRIVATE
      firefly bench_messages bench_support)

  add_executable(firefly_bench_timeout bench_timeout.cpp)
  target_link_libraries(firefly_bench_timeout PRIVATE
      firefly bench_messages bench_support)
  if(WIN32)
    # timeBeginPeriod/timeEndPeriod：仅 --high-res 对照测量用。
    target_link_libraries(firefly_bench_timeout PRIVATE winmm)
  endif()

  if(MSVC)
    foreach(_bench_tgt IN ITEMS bench_messages bench_support firefly_bench_pubsub
                               firefly_bench_rpc firefly_bench_scaling
                               firefly_bench_soak firefly_bench_timeout)
      target_compile_options(${_bench_tgt} PRIVATE /utf-8 /EHsc)
    endforeach()
  endif()

  # 结构 smoke 进 CTest：只有在测试与基准都打开时才注册，避免默认构建多一条
  # 需要额外二进制的用例。
  if(BUILD_TESTING AND Python3_Interpreter_FOUND)
    add_test(NAME bench_smoke
             COMMAND ${Python3_EXECUTABLE}
                     ${FIREFLY_SOURCE_DIR}/scripts/bench_smoke.py
                     $<TARGET_FILE:firefly_bench_pubsub>
                     $<TARGET_FILE:firefly_bench_rpc>
                     $<TARGET_FILE:firefly_bench_scaling>
                     $<TARGET_FILE:firefly_bench_soak>
                     $<TARGET_FILE:firefly_bench_timeout>)
    set_tests_properties(bench_smoke PROPERTIES
        TIMEOUT 180
        RUN_SERIAL TRUE
        RESOURCE_LOCK firefly_registry_port)
  endif()
endif()
