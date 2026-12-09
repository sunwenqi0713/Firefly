# 顶层配置与安装包配置共用的 Protobuf 查找（第一批 1.4）。
#
# 成功判据只有一个：存在可用的 protobuf::libprotobuf 目标。先按 CONFIG 找，
# 只装了发行版开发包（仅 FindProtobuf 模块）时回退 MODULE，避免两处配置对
# 「什么算找到」给出不同答案。
#
# firefly_find_protobuf(<out_var>) 把布尔结果写回 out_var：
#   - 顶层：调用方据此 FATAL_ERROR；
#   - 包配置：调用方据此设置 <Package>_FOUND / <Package>_NOT_FOUND_MESSAGE，
#     保持 find_package(... QUIET) 的语义。
function(firefly_find_protobuf out_var)
  if(TARGET protobuf::libprotobuf)
    set(${out_var} TRUE PARENT_SCOPE)
    return()
  endif()

  find_package(protobuf CONFIG QUIET)
  if(TARGET protobuf::libprotobuf)
    set(${out_var} TRUE PARENT_SCOPE)
    return()
  endif()

  # MODULE 模式用官方包名 Protobuf（FindProtobuf.cmake 的包名），避免
  # find_package_handle_standard_args 的包名不一致告警；目标名同样是
  # protobuf::libprotobuf。
  find_package(Protobuf MODULE QUIET)
  if(TARGET protobuf::libprotobuf)
    set(${out_var} TRUE PARENT_SCOPE)
    return()
  endif()

  set(${out_var} FALSE PARENT_SCOPE)
endfunction()
