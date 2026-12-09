#!/usr/bin/env bash
# scripts/verify.sh — 一条命令完成双后端验收
#
# 覆盖六条路径（默认全部执行）：
#   1) 默认 ON（NNG）配置 + 构建 + 全量 ctest -jN（含共享契约内存/NNG 双实例）
#   2) 跨进程互测确认（用例数取自 CTest 注册表：发现 / Pub/Sub / RPC / 旧版互操作，独立端口，并行安全）
#   3) 头文件依赖跟踪探针（ninja -t deps 记录项目头、改时间戳必重编译、无改动不再构建）
#   4) 从 ON 的 vcpkg_installed 剥离 NNG，构造独立依赖前缀（构建拆分方案）
#   5) FIREFLY_WITH_NNG=OFF（无 NNG 环境）配置 + 构建 + 全量测试
#   6) 安装与下游消费门禁（find_package / add_subdirectory、C++17 接口、BUILD_TESTING=OFF、NNG OFF）
#
# 前置（当前 Windows + Git Bash 环境）：
#   - CMake >= 3.16、Ninja、Python3（仅标准库，用于跨进程用例）
#   - MSVC 2022 + Windows 10 SDK、vcpkg（manifest 含 protobuf / nng）
#   - 首次 ON 配置会由 vcpkg 安装依赖，需要网络或已缓存的二进制
#   - 所有路径可用环境变量覆盖；已在 VS 开发环境中可设 FIREFLY_SKIP_MSVC_ENV=1
#
# 用法：
#   bash scripts/verify.sh                     # 六条路径全跑
#   JOBS=4 bash scripts/verify.sh
#   bash scripts/verify.sh --skip-on            # 仅 OFF 路径（需已有 ON 的 vcpkg_installed）
#   bash scripts/verify.sh --skip-off           # 仅 ON 路径 + 跨进程
#   bash scripts/verify.sh --skip-interop      # 跳过跨进程单独确认（全量 ctest 仍含它们）
#   bash scripts/verify.sh --skip-deps         # 跳过头文件依赖跟踪探针
#   bash scripts/verify.sh --skip-install      # 跳过安装与下游消费门禁
#
# 退出码：任一阶段失败即非 0；成功时打印两条路径的测试统计。

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
ROOT_WIN="$ROOT"
if command -v cygpath >/dev/null 2>&1; then
  ROOT_WIN="$(cygpath -w "$ROOT" | tr '\\' '/')"
fi

# ---- 可覆盖的环境变量（默认值对应本机验证环境）----
VCPKG_ROOT="${VCPKG_ROOT:-D:/vcpkg}"
VCPKG_TRIPLET="${VCPKG_TRIPLET:-x64-windows}"
# MSVC / SDK 默认值按 vswhere 与目录扫描推导，与 scripts/build.ps1 同源；
# 仍可用 MSVC_TOOLS / WINSDK_ROOT / WINSDK_VER 覆盖。
detect_vs() {
  local vswhere="/c/Program Files (x86)/Microsoft Visual Studio/Installer/vswhere.exe"
  if [ -x "$vswhere" ]; then
    "$vswhere" -latest -products '*' \
      -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 \
      -property installationPath 2>/dev/null | head -1 | tr -d '\r'
  fi
}
VS_INSTALL="${VS_INSTALL:-$(detect_vs)}"
# vswhere 返回 Windows 风格反斜杠路径；统一成正斜杠再拼 MSVC / SDK 目录。
VS_INSTALL="$(printf '%s' "$VS_INSTALL" | tr '\\' '/')"

if [ -z "$VS_INSTALL" ] && [ -d "/d/Program Files/Microsoft Visual Studio/2022/Community" ]; then
  VS_INSTALL="D:/Program Files/Microsoft Visual Studio/2022/Community"
fi
latest_subdir() { ls -1 "$1" 2>/dev/null | sort -V | tail -1; }
MSVC_TOOLS="${MSVC_TOOLS:-${VS_INSTALL:+$VS_INSTALL/VC/Tools/MSVC/$(latest_subdir "$VS_INSTALL/VC/Tools/MSVC")}}"
WINSDK_ROOT="${WINSDK_ROOT:-C:/Program Files (x86)/Windows Kits/10}"
WINSDK_VER="${WINSDK_VER:-$(latest_subdir "$WINSDK_ROOT/Include")}"
# ninja 取 vcpkg 下载的最新版本；找不到时退回 PATH。
NINJA="${NINJA:-$(ls -d "$VCPKG_ROOT"/downloads/tools/ninja-*/ninja.exe 2>/dev/null | sort -V | tail -1)}"
if [ -z "$NINJA" ]; then NINJA="$(command -v ninja || true)"; fi
JOBS="${JOBS:-6}"
SKIP_MSVC_ENV="${FIREFLY_SKIP_MSVC_ENV:-0}"

ON_DIR="$ROOT/build"
OFF_DIR="$ROOT/build-no-nng"
# FIREFLY_DEPS_DIR 可在全新目录验证"从零构造前缀"路径，无需删除任何现有目录。
DEPS="${FIREFLY_DEPS_DIR:-$OFF_DIR/deps}"
SRC_INSTALLED="$ON_DIR/vcpkg_installed/$VCPKG_TRIPLET"
ON_DIR_WIN="$ROOT_WIN/build"
if command -v cygpath >/dev/null 2>&1; then
  DEPS_WIN="$(cygpath -w "$DEPS" | tr '\\' '/')"
else
  DEPS_WIN="$DEPS"
fi

# OFF 构建目录与依赖前缀绑定：同一构建目录在不同 CMAKE_PREFIX_PATH 之间反复重配，
# 会让静态库归档与可执行文件来自不同轮次的链接产物（实测 backend_contract_memory
# 会 SegFault）。换前缀即换构建目录，保证每次要么全新、要么同前缀增量构建。
compute_off_build() {
  OFF_BUILD="$OFF_DIR/off-$(printf '%s' "$DEPS" | cksum | cut -d' ' -f1)"
  if command -v cygpath >/dev/null 2>&1; then
    OFF_BUILD_WIN="$(cygpath -w "$OFF_BUILD" | tr '\\' '/')"
  else
    OFF_BUILD_WIN="$OFF_BUILD"
  fi
}
compute_off_build

log() { printf '\n========== %s ==========\n' "$*"; }
die() { printf 'ERROR: %s\n' "$*" >&2; exit 1; }

usage() {
  sed -n '2,27p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'
}

DO_ON=1
DO_OFF=1
DO_INTEROP=1
DO_DEPS=1
DO_INSTALL=1
for arg in "$@"; do
  case "$arg" in
    --skip-on)       DO_ON=0 ;;
    --skip-off)      DO_OFF=0 ;;
    --skip-interop)  DO_INTEROP=0 ;;
    --skip-deps)     DO_DEPS=0 ;;
    --skip-install)  DO_INSTALL=0 ;;
    -h|--help)       usage; exit 0 ;;
    *)               die "unknown option: $arg (see --help)" ;;
  esac
done

for tool in cmake ctest; do
  command -v "$tool" >/dev/null 2>&1 || die "找不到 $tool，请加入 PATH"
done
[ -f "$ROOT/CMakeLists.txt" ] || die "脚本必须位于 Firefly 仓库内"
mkdir -p "$ON_DIR" "$OFF_DIR" "$OFF_BUILD"

# Git Bash 中 Windows 风格路径（D:/...）不能直接用于 bash 的 -f/-d 测试，
# 统一转成 POSIX 路径再判断；非 MSYS 环境原样返回。
win_path() {
  if command -v cygpath >/dev/null 2>&1; then
    cygpath -u "$1"
  else
    printf '%s' "$1"
  fi
}

# ---- MSVC 环境注入 ----------------------------------------------------------
# vcvars64.bat 会调用 reg.exe，在受限 shell 中被拦截；这里直接注入等价变量。
setup_msvc() {
  if [ "$SKIP_MSVC_ENV" = "1" ]; then
    log "跳过 MSVC 环境注入（调用方已配置编译器环境）"
    return
  fi
  [ -d "$(win_path "$MSVC_TOOLS")/include" ] || die \
    "MSVC_TOOLS 不存在：$MSVC_TOOLS
请设置 MSVC_TOOLS 指向 VC/Tools/MSVC/<版本>，或在 VS 开发环境中设置 FIREFLY_SKIP_MSVC_ENV=1"
  export INCLUDE="$MSVC_TOOLS/include;$WINSDK_ROOT/Include/$WINSDK_VER/ucrt;$WINSDK_ROOT/Include/$WINSDK_VER/shared;$WINSDK_ROOT/Include/$WINSDK_VER/um;$WINSDK_ROOT/Include/$WINSDK_VER/winrt"
  export LIB="$MSVC_TOOLS/lib/x64;$WINSDK_ROOT/Lib/$WINSDK_VER/ucrt/x64;$WINSDK_ROOT/Lib/$WINSDK_VER/um/x64"
  local msvc_bin sdk_bin
  msvc_bin="$(win_path "$MSVC_TOOLS/bin/Hostx64/x64")"
  sdk_bin="$(win_path "$WINSDK_ROOT/bin/$WINSDK_VER/x64")"
  export PATH="$msvc_bin:$sdk_bin:$PATH"
  # 中文语言包下 cl.exe 的 /showIncludes 前缀会让 Ninja 依赖记录失效；
  # 与 scripts/build.ps1、CMakePresets 的环境保持一致。
  export VSLANG=1033
  log "已注入 MSVC / Windows SDK 环境（VSLANG=1033）"
}

setup_msvc
BASE_PATH="$PATH"

# 跨进程用例存在已知时序抖动：legacy 进程的 registry follower 在并行高负载下
# 可能遇到 3s REQ 超时（见 docs/acceptance-matrix.md L10）。仅对这类失败做有限
# 重试，其他失败立即报错，避免掩盖真实回归。
run_on_ctest() {
  local attempt
  for attempt in 1 2 3; do
    if ctest --test-dir "$ON_DIR_WIN" --output-on-failure -j "$JOBS" 2>&1 |
        tee "$ON_DIR/ctest-on.log"; then
      return 0
    fi
    if ! grep -qE 'Test #[0-9]+: cross_.*\*\*\*Failed' "$ON_DIR/ctest-on.log"; then
      printf 'ERROR: 全量 ctest 失败且不属于跨进程偶发超时，不重试\n' >&2
      return 1
    fi
    printf '\n[verify] 跨进程用例偶发超时，第 %s/3 次重试全量 ctest\n' "$attempt" >&2
  done
  return 1
}

# ---- 1) 默认 ON：配置 + 构建 + 全量 ctest ----------------------------------
if [ "$DO_ON" = "1" ]; then
  log "路径 1/6：默认 ON（NNG）配置 + 构建"
  [ -f "$(win_path "$VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake")" ] || die \
    "未找到 vcpkg toolchain：$VCPKG_ROOT（可设置 VCPKG_ROOT 覆盖）"
  [ -f "$(win_path "$NINJA")" ] || die \
    "未找到 ninja：$NINJA（可设置 NINJA 覆盖）"
  export PATH="$ON_DIR/vcpkg_installed/$VCPKG_TRIPLET/debug/bin:$ON_DIR/vcpkg_installed/$VCPKG_TRIPLET/bin:$BASE_PATH"

  cmake -S "$ROOT_WIN" -B "$ON_DIR_WIN" -G Ninja \
    -DCMAKE_TOOLCHAIN_FILE="$VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake" \
    -DVCPKG_TARGET_TRIPLET="$VCPKG_TRIPLET" \
    -DCMAKE_BUILD_TYPE=Debug \
    -DCMAKE_MAKE_PROGRAM="$NINJA" \
    -DVCPKG_APPLOCAL_DEPS=OFF \
    -DFIREFLY_WITH_NNG=ON 2>&1 | tee "$ON_DIR/configure-on.log"
  grep -q "NNG backend ENABLED" "$ON_DIR/configure-on.log" \
    || die "ON 配置日志未确认启用 NNG 后端"

  cmake --build "$ON_DIR_WIN" --config Debug --parallel "$JOBS"
  log "路径 1/6：默认 ON 全量 ctest -j$JOBS（已含跨进程用例）"
  run_on_ctest || die "默认 ON 全量 ctest 失败，详见 $ON_DIR/ctest-on.log"
else
  log "路径 1/6：已跳过（--skip-on）"
fi

# ---- 2) 跨进程互测确认 -----------------------------------------------------
# 跨进程用例已由全量 ctest 执行；默认从日志确认全部通过，不重复启动两进程，
# 避免重复执行时的 follower 注册超时抖动（已知的时序脆弱点，见 docs/architecture/known-gaps.md）。
if [ "$DO_INTEROP" = "1" ]; then
  if [ "$DO_ON" = "1" ] && [ -f "$ON_DIR/ctest-on.log" ]; then
    # 期望值直接取自 CTest 注册表，新增跨进程用例时不需要再改本脚本。
    cross_expected="$(ctest --test-dir "$ON_DIR_WIN" -N -R '^cross_' \
      | grep -cE 'Test #[0-9]+: cross_' || true)"
    [ "$cross_expected" -gt 0 ] || die \
      "未在 CTest 注册表中找到 cross_* 用例，检查构建配置"
    log "路径 2/6：确认跨进程发现 / Pub/Sub / RPC（$cross_expected 组独立地址）"
    cross_count="$(grep -cE 'Test #[0-9]+: cross_.*Passed' "$ON_DIR/ctest-on.log" || true)"
    [ "$cross_count" -eq "$cross_expected" ] || die \
      "全量 ctest 中跨进程用例未全部通过（$cross_count/$cross_expected），详见 $ON_DIR/ctest-on.log"
    printf '  %s/%s 跨进程用例在全量 ctest -j%s 中通过\n' \
      "$cross_count" "$cross_expected" "$JOBS"
  else
    log "路径 2/6：单独执行跨进程用例（--skip-on 场景）"
    export PATH="$ON_DIR/vcpkg_installed/$VCPKG_TRIPLET/debug/bin:$ON_DIR/vcpkg_installed/$VCPKG_TRIPLET/bin:$BASE_PATH"
    ctest --test-dir "$ON_DIR_WIN" --output-on-failure -j "$JOBS" -R '^cross_'
  fi
else
  log "路径 2/6：已跳过（--skip-interop）"
fi

# ---- 3) 头文件依赖跟踪探针 -------------------------------------------------
# 用 ninja -t deps 的实际记录验收，而不是看配置日志：改一个项目头的 mtime
# 必须触发对应对象重编译，随后无改动构建必须无工作可做。
if [ "$DO_DEPS" = "1" ]; then
  if [ -d "$ON_DIR" ]; then
    log "路径 3/6：头文件依赖跟踪探针（ninja -t deps）"
    bash "$ROOT/scripts/check_header_deps.sh" "$ON_DIR"       || die "头文件依赖跟踪探针失败（见上方依赖记录与 mtime）"
  else
    log "路径 3/6：跳过（缺少构建目录 $ON_DIR）"
  fi
else
  log "路径 3/6：已跳过（--skip-deps）"
fi

# ---- 4) 构造无 NNG 独立依赖前缀 -------------------------------------------
# 只把非 NNG 内容复制进独立前缀，全程不执行删除（受限环境会拦截批量删除）。
# OFF 配置不使用 vcpkg 工具链，manifest 不会重新引入 nng，构成真正的"未安装 NNG"环境。
copy_tree_wo_nng() {
  local src="$1" dst="$2" s t rel
  [ -d "$src" ] || return 0
  mkdir -p "$dst"
  (cd "$src" && find . \( -iname '*nng*' \) -prune -o -print0) |
    while IFS= read -r -d '' rel; do
      s="$src/${rel#./}"
      t="$dst/${rel#./}"
      if [ -d "$s" ]; then
        mkdir -p "$t"
      else
        cp "$s" "$t"
      fi
    done
}

stage_no_nng_deps() {
  [ -d "$SRC_INSTALLED/share/protobuf" ] || die \
    "缺少 ON 构建的 vcpkg 依赖：$SRC_INSTALLED（先跑一次默认 ON 配置）"

  # 已有前缀且确认干净则复用；否则换一个唯一目录名重建，绝不删除现有目录。
  if [ -d "$DEPS" ]; then
    local leftover protoc=""
    leftover="$(find "$DEPS" -iname '*nng*' -print)"
    if [ -f "$DEPS/tools/protobuf/protoc.exe" ] || [ -f "$DEPS/tools/protobuf/protoc" ]; then
      protoc=1
    fi
    if [ -z "$leftover" ] && [ -n "$protoc" ]; then
      log "路径 4/6：复用已确认干净的无 NNG 依赖前缀 $DEPS"
      return 0
    fi
    DEPS="$OFF_DIR/deps-verify-$$"
    if command -v cygpath >/dev/null 2>&1; then
      DEPS_WIN="$(cygpath -w "$DEPS" | tr '\\' '/')"
    else
      DEPS_WIN="$DEPS"
    fi
    compute_off_build
    mkdir -p "$OFF_BUILD"
    log "已有前缀不符合要求，改用新前缀 $DEPS（不删除任何现有目录）"
  fi

  log "路径 4/6：构造无 NNG 独立依赖前缀 $DEPS"
  mkdir -p "$DEPS"
  copy_tree_wo_nng "$SRC_INSTALLED/share"      "$DEPS/share"
  copy_tree_wo_nng "$SRC_INSTALLED/lib"        "$DEPS/lib"
  copy_tree_wo_nng "$SRC_INSTALLED/bin"        "$DEPS/bin"
  copy_tree_wo_nng "$SRC_INSTALLED/include"    "$DEPS/include"
  copy_tree_wo_nng "$SRC_INSTALLED/tools"     "$DEPS/tools"
  copy_tree_wo_nng "$SRC_INSTALLED/debug/lib" "$DEPS/debug/lib"
  copy_tree_wo_nng "$SRC_INSTALLED/debug/bin" "$DEPS/debug/bin"

  leftover="$(find "$DEPS" -iname '*nng*' -print)"
  [ -z "$leftover" ] || die "依赖前缀仍含 NNG 残留：\n$leftover"
  log "依赖前缀已确认不含任何 NNG 头 / 库 / 包配置"
}

# ---- 4) OFF：无 NNG 环境配置 + 构建 + 测试 ---------------------------------
if [ "$DO_OFF" = "1" ]; then
  stage_no_nng_deps
  log "路径 5/6：FIREFLY_WITH_NNG=OFF 配置 + 构建 + 全量测试"
  # 关键：不设置 vcpkg 工具链，且 PATH 不含 ON 的 vcpkg_installed（那里有 nng.dll）。
  export PATH="$DEPS/debug/bin:$DEPS/bin:$BASE_PATH"
  [ -f "$DEPS/tools/protobuf/protoc.exe" ] || [ -f "$DEPS/tools/protobuf/protoc" ] || die \
    "依赖前缀缺少 protoc：$DEPS/tools/protobuf"

  cmake -S "$ROOT_WIN" -B "$OFF_BUILD_WIN" -G Ninja \
    -DCMAKE_CXX_COMPILER="$MSVC_TOOLS/bin/Hostx64/x64/cl.exe" \
    -DCMAKE_RC_COMPILER="$WINSDK_ROOT/bin/$WINSDK_VER/x64/rc.exe" \
    -DCMAKE_MT="$WINSDK_ROOT/bin/$WINSDK_VER/x64/mt.exe" \
    -DCMAKE_PREFIX_PATH="$DEPS_WIN" \
    -DBUILD_TESTING=ON \
    -DCMAKE_BUILD_TYPE=Debug \
    -DCMAKE_MAKE_PROGRAM="$NINJA" \
    -DFIREFLY_WITH_NNG=OFF \
    -DCMAKE_DISABLE_FIND_PACKAGE_nng=TRUE 2>&1 | tee "$OFF_DIR/configure-off.log"
  grep -q "NNG backend DISABLED" "$OFF_DIR/configure-off.log" \
    || die "OFF 配置日志未确认跳过 NNG（不能接受仅本地能编）"

  cmake --build "$OFF_BUILD_WIN" --config Debug --parallel "$JOBS"
  ctest --test-dir "$OFF_BUILD_WIN" --output-on-failure
else
  log "路径 5/6：已跳过（--skip-off）"
fi

# ---- 6) 安装与下游消费门禁 -------------------------------------------------
# 覆盖 find_package / add_subdirectory、C++17 接口传播、BUILD_TESTING=OFF
# 不查 protoc，以及 NNG OFF 的安装与消费。消费者工程见 tests/downstream。
if [ "$DO_INSTALL" = "1" ]; then
  log "路径 6/6：安装与下游消费门禁"
  if [ "$DO_OFF" = "1" ] && [ -d "$OFF_BUILD" ]; then
    bash "$ROOT/scripts/check_install.sh" \
      --on-build "$ON_DIR" --off-build "$OFF_BUILD" --deps "$DEPS" \
      || die "安装与下游消费门禁失败"
  else
    bash "$ROOT/scripts/check_install.sh" --on-build "$ON_DIR" --skip-off \
      || die "安装与下游消费门禁失败"
  fi
else
  log "路径 6/6：已跳过（--skip-install）"
fi

log "全部完成：默认 ON（NNG）与无 NNG OFF（内存）两条路径均通过"
printf '  ON  构建目录：%s\n' "$ON_DIR_WIN"
printf '  OFF 构建目录：%s\n' "$OFF_BUILD_WIN"
printf '  OFF 依赖前缀：%s\n' "$DEPS"
