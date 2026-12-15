# Firefly 构建辅助函数，由根 CMakeLists 在定义 target 前 include。
# 路径基准统一用 FIREFLY_SOURCE_DIR（仓库根），避免在子目录调用时漂移。

# 后端 object 的私有 include 根、线程依赖与编译定义。
function(configure_firefly_object target)
  target_include_directories(${target} PRIVATE
      ${FIREFLY_SOURCE_DIR}/include
      ${FIREFLY_SOURCE_DIR}/src)
  target_link_libraries(${target} PUBLIC Threads::Threads)
  target_compile_definitions(${target} PUBLIC
      FIREFLY_WITH_NNG=${FIREFLY_WITH_NNG_DEFINE})
endfunction()

# 公开边界自检：对外 target 的 INTERFACE include 只能是 include/。若日后有人
# 把 src/ 加回 PUBLIC，配置阶段直接失败，避免"消费者悄悄依赖私有布局"。
function(firefly_assert_public_includes target)
  if(NOT TARGET ${target})
    return()
  endif()
  get_target_property(_public_includes ${target}
                      INTERFACE_INCLUDE_DIRECTORIES)
  foreach(_dir IN LISTS _public_includes)
    string(FIND "${_dir}" "${FIREFLY_SOURCE_DIR}/src" _src_pos)
    if(NOT _src_pos EQUAL -1)
      message(FATAL_ERROR
          "${target} 对外暴露了 ${FIREFLY_SOURCE_DIR}/src；"
          "内部头路径只能经 firefly_internal 提供给测试")
    endif()
  endforeach()
endfunction()

# 注册一个链接 firefly + test_messages 的测试可执行文件与同名 CTest 用例。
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
