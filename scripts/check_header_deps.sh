#!/usr/bin/env bash
# scripts/check_header_deps.sh — Windows / Ninja 头文件依赖跟踪探针（第一批 1.1）
#
# 用"实际包含项目头文件的对象"验收依赖记录，而不是看配置日志：
#   1) ninja -t deps 必须列出 include/firefly 下的头文件；
#   2) 只改头文件的时间戳，该对象必须重编译；
#   3) 紧接着再跑一次构建，必须无工作可做。
#
# 用法：
#   bash scripts/check_header_deps.sh [build-dir]
#
# 失败即非 0，并打印依赖记录与前后的 mtime，便于定位是"未记录依赖"还是
# "记录了但未触发重编译"。

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD="${1:-$ROOT/build}"

die() { printf 'ERROR: %s\n' "$*" >&2; exit 1; }
log() { printf '\n===== %s =====\n' "$*"; }

[ -f "$BUILD/build.ninja" ] || die "不是 Ninja 构建目录：$BUILD"
[ -f "$BUILD/CMakeCache.txt" ] || die "缺少 CMakeCache.txt：$BUILD"

NINJA="$(sed -n 's/^CMAKE_MAKE_PROGRAM:[^=]*=//p' "$BUILD/CMakeCache.txt" | head -1)"
if [ ! -x "$NINJA" ]; then
  NINJA="$(command -v ninja || true)"
fi
[ -n "$NINJA" ] && [ -x "$NINJA" ] || die "找不到 ninja（CMakeCache 的 CMAKE_MAKE_PROGRAM 无效）"

# 选取一个确定包含项目头文件的编译单元：Core 的 writer_core.cc 引入公共头与私有头。
# 限定在 src/core 下，避免误选历史布局遗留的同名对象。
OBJ_REL="$(cd "$BUILD" && find CMakeFiles/firefly_core_objects.dir/src -type f \
  \( -name 'writer_core.cc.obj' -o -name 'writer_core.cc.o' \) | head -1)"
[ -n "$OBJ_REL" ] || die "找不到 src/core/writer_core.cc 的目标文件（先完成一次构建）"
OBJ="$BUILD/$OBJ_REL"
[ -f "$OBJ" ] || die "目标文件不存在：$OBJ（先完成一次构建）"

HEADER="$ROOT/include/firefly/common/types.h"
[ -f "$HEADER" ] || die "缺少探针头文件：$HEADER"

log "1/3 依赖记录：$OBJ_REL"
# ninja 对未知目标返回非 0：显式接管，避免 set -e 直接退出而丢失诊断。
DEPS_OUT="$("$NINJA" -C "$BUILD" -t deps "$OBJ_REL" 2>&1)" || true
[ -n "$DEPS_OUT" ] || die "ninja -t deps 没有返回记录：$OBJ_REL（该对象未由本次构建产生？）"
printf '%s\n' "$DEPS_OUT" | head -20
printf '%s\n' "$DEPS_OUT" | grep -q "include/firefly/common/types.h" \
  || die "依赖记录里没有 include/firefly/common/types.h：Ninja 未记录项目头文件"
printf '%s\n' "$DEPS_OUT" | grep -qE "#deps [1-9]" \
  || die "依赖记录为 #deps 0：/showIncludes 前缀未被识别（检查 VSLANG 与代码页）"

mtime_of() {
  if stat -c %Y "$1" >/dev/null 2>&1; then
    stat -c %Y "$1"
  else
    stat -f %m "$1"
  fi
}

BEFORE="$(mtime_of "$OBJ")"
sleep 1  # 让 mtime 粒度足够区分（FAT/NTFS 均可）

log "2/3 只改时间戳后必须重编译：$HEADER"
touch "$HEADER"
if ! BUILD_OUT="$("$NINJA" -C "$BUILD" "$OBJ_REL" 2>&1)"; then
  printf '%s\n' "$BUILD_OUT" | tail -20 >&2
  die "重建 $OBJ_REL 失败：确认已在 MSVC 环境中运行（scripts/build.ps1 或 verify.sh 会注入）"
fi
printf '%s\n' "$BUILD_OUT" | tail -5
AFTER="$(mtime_of "$OBJ")"
if [ "$AFTER" = "$BEFORE" ]; then
  die "头文件时间戳变化后目标文件未重编译（依赖未生效）"
fi
printf '  重编译确认：mtime %s -> %s\n' "$BEFORE" "$AFTER"

log "3/3 全量构建必须先收敛，再做到无工作可做"
# 被改对象的消费者（静态库与可执行文件）需要重新链接一次；收敛后再跑一次
# 才是「无改动构建」。只跑第一次就断言 no work to do 会把重链接误判为不收敛。
FULL_OUT="$("$NINJA" -C "$BUILD" 2>&1)" || {
  printf '%s\n' "$FULL_OUT" | tail -20 >&2
  die "全量构建失败"
}
NOOP_OUT="$("$NINJA" -C "$BUILD" 2>&1)" || {
  printf '%s\n' "$NOOP_OUT" | tail -20 >&2
  die "第二次无改动构建失败"
}
printf '%s\n' "$NOOP_OUT" | tail -3
printf '%s\n' "$NOOP_OUT" | grep -q "no work to do" \
  || die "收敛后的无改动构建仍有工作：增量构建不收敛"

log "头文件依赖跟踪探针通过"
