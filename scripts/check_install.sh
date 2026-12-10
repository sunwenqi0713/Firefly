#!/usr/bin/env bash
# scripts/check_install.sh — 安装与下游消费门禁（第一批 1.4）
#
# 覆盖：
#   1) 默认 ON 构建的 cmake --install 产物被独立工程 find_package 消费
#      （firefly::firefly 与 firefly::core 各一次）；
#   2) 同一份消费者工程改用 add_subdirectory + BUILD_TESTING=OFF 接入，
#      不要求 protoc、不生成测试（ctest -N 为 0）；
#   3) 两种接入都断言 Firefly 的 target 接口自带 cxx_std_17；
#   4) 给了 OFF 构建目录时，安装无 NNG 产物并在只有非 NNG 依赖前缀的环境中
#      find_package 消费；用 -DCMAKE_DISABLE_FIND_PACKAGE_nng=TRUE 证明包配置
#      没有查找 NNG，且运行期 PATH 不含 NNG。
#
# 用法：
#   bash scripts/check_install.sh                       # 用 build/ 与 build-no-nng/off-*
#   bash scripts/check_install.sh --on-build build --off-build build-no-nng/off-xxx
#   bash scripts/check_install.sh --skip-off            # 只验证 ON 安装消费
#
# 任一阶段失败即非 0；工作目录在 build-gate/ 下，不污染已有构建目录。

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"

VCPKG_ROOT="${VCPKG_ROOT:-D:/vcpkg}"
# triplet 不在这里写死：Linux CI 只导出了 VCPKG_ROOT，写死 x64-windows 会让
# vcpkg_installed/<triplet> 指向不存在的目录，消费侧 find_package 随即找不到
# protobuf / nng。留空，下面从 ON 构建目录的缓存推导。
VCPKG_TRIPLET="${VCPKG_TRIPLET:-}"
JOBS="${JOBS:-6}"
WORK="${FIREFLY_GATE_DIR:-$ROOT/build-gate}"
ON_BUILD="$ROOT/build"
OFF_BUILD=""
DEPS="${FIREFLY_DEPS_DIR:-$ROOT/build-no-nng/deps}"
SKIP_OFF=0

while [ $# -gt 0 ]; do
  case "$1" in
    --on-build)   ON_BUILD="$2"; shift 2 ;;
    --off-build)  OFF_BUILD="$2"; shift 2 ;;
    --deps)       DEPS="$2"; shift 2 ;;
    --work)       WORK="$2"; shift 2 ;;
    --skip-off)   SKIP_OFF=1; shift ;;
    -h|--help)    sed -n '2,22p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'; exit 0 ;;
    *) printf 'ERROR: unknown option %s\n' "$1" >&2; exit 2 ;;
  esac
done

log() { printf '\n===== %s =====\n' "$*"; }
# 统一成绝对 POSIX 路径：相对路径经 cygpath 转换后仍是相对路径，
# 会被 CMake 解释成相对构建目录，导致包找不到。
abs_dir() {
  if [ -d "$1" ]; then (cd "$1" && pwd); else printf '%s' "$1"; fi
}
die() { printf 'ERROR: %s\n' "$*" >&2; exit 1; }
win() { if command -v cygpath >/dev/null 2>&1; then cygpath -w "$1" | tr '\\' '/'; else printf '%s' "$1"; fi; }

# OFF 构建目录默认取 verify.sh 生成的、与依赖前缀绑定的目录（off-<cksum>）。
if [ -z "$OFF_BUILD" ] && [ "$SKIP_OFF" = "0" ]; then
  OFF_BUILD="$(ls -d "$ROOT"/build-no-nng/off-* 2>/dev/null | head -1 || true)"
fi

ON_BUILD="$(abs_dir "$ON_BUILD")"
DEPS="$(abs_dir "$DEPS")"
if [ -n "$OFF_BUILD" ]; then OFF_BUILD="$(abs_dir "$OFF_BUILD")"; fi

# 以实际构建目录为准取 triplet：这是唯一能跨 Windows / Linux 都对的口径。
# 缓存里没有该条目时（非 vcpkg 构建）才退回平台默认值。
if [ -z "$VCPKG_TRIPLET" ] && [ -f "$ON_BUILD/CMakeCache.txt" ]; then
  VCPKG_TRIPLET="$(sed -n 's/^VCPKG_TARGET_TRIPLET:[A-Z]*=//p' \
    "$ON_BUILD/CMakeCache.txt" | head -1)"
fi
VCPKG_TRIPLET="${VCPKG_TRIPLET:-x64-windows}"

command -v cmake >/dev/null 2>&1 || die "找不到 cmake"
# 消费者工程同样用 Ninja；verify.sh 的调用方可能只把 ninja 放在 vcpkg 下载目录。
if ! command -v ninja >/dev/null 2>&1; then
  ninja_cand="$(ls -d "$VCPKG_ROOT"/downloads/tools/ninja-*/ninja.exe 2>/dev/null | sort -V | tail -1)"
  if [ -z "$ninja_cand" ]; then
    ninja_cand="$(ls -d "$VCPKG_ROOT"/downloads/tools/ninja-*/ninja 2>/dev/null | sort -V | tail -1)"
  fi
  if [ -n "$ninja_cand" ]; then
    # VCPKG_ROOT 常写成 Windows 风格（D:/vcpkg），PATH 条目必须是 POSIX 路径。
    ninja_dir="$(dirname "$ninja_cand")"
    if command -v cygpath >/dev/null 2>&1; then
      ninja_dir="$(cygpath -u "$ninja_dir")"
    fi
    PATH="$ninja_dir:$PATH"
    export PATH
  fi
fi
command -v ninja >/dev/null 2>&1 || die "找不到 ninja（消费者工程需要）"
[ -d "$ON_BUILD" ] || die "缺少 ON 构建目录：$ON_BUILD（先跑 scripts/verify.sh）"
[ -f "$ON_BUILD/build.ninja" ] || die "$ON_BUILD 不是 Ninja 构建目录"

CONSUMER="$ROOT/tests/downstream"
[ -f "$CONSUMER/CMakeLists.txt" ] || die "缺少下游消费者工程：$CONSUMER"

mkdir -p "$WORK"
WORK="$(cd "$WORK" && pwd)"
BASE_PATH="$PATH"

# ON 消费者用 vcpkg 工具链取 protobuf / nng；拿不到时退回 CMAKE_PREFIX_PATH 模式
# 并在日志里说明（Linux 系统包环境）。
TOOLCHAIN="$VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake"
if [ -f "$TOOLCHAIN" ]; then
  VCPKG_ARGS=(-DCMAKE_TOOLCHAIN_FILE="$(win "$TOOLCHAIN")" -DVCPKG_TARGET_TRIPLET="$VCPKG_TRIPLET")
  # 消费者工程没有 vcpkg.json，工具链会去看 classic 安装树；显式指向本仓库
  # manifest 安装的包目录，protobuf / nng 才找得到。
  ON_DEPS_PREFIX="$(win "$ON_BUILD/vcpkg_installed/$VCPKG_TRIPLET")"
  ON_CONSUME_PREFIX="$(win "$ON_BUILD/vcpkg_installed/$VCPKG_TRIPLET");$(win "$WORK/prefix-on")"
  ON_RUN_PATH="$ON_BUILD/vcpkg_installed/$VCPKG_TRIPLET/debug/bin:$ON_BUILD/vcpkg_installed/$VCPKG_TRIPLET/bin:$BASE_PATH"
else
  VCPKG_ARGS=()
  ON_DEPS_PREFIX=""
  ON_CONSUME_PREFIX="$(win "$WORK/prefix-on")"
  ON_RUN_PATH="$BASE_PATH"
  printf '提示：未找到 %s，ON 消费依赖调用方提供的 protobuf/nng 包路径\n' "$TOOLCHAIN"
fi

# <build-dir> <描述> <运行期 PATH> -- <cmake args...>
build_and_run() {
  local dir="$1" desc="$2" run_path="$3"
  shift 4  # 跳过末尾的 "--"
  log "配置 + 构建 + 运行：$desc"
  mkdir -p "$dir"
  cmake -S "$(win "$CONSUMER")" -B "$(win "$dir")" -G Ninja "$@" \
    2>&1 | tee "$dir/configure.log"
  cmake --build "$(win "$dir")" --config Debug --parallel "$JOBS" \
    2>&1 | tee "$dir/build.log"
  local exe
  exe="$(find "$dir" -maxdepth 3 -type f \( -name 'firefly_downstream' -o -name 'firefly_downstream.exe' \) | head -1)"
  [ -n "$exe" ] || die "$desc: 未产出 firefly_downstream 可执行文件"
  printf '  %s\n' "$(PATH="$run_path" "$exe")"
}

# ---------------- 1) ON 安装 + find_package 消费 ----------------
log "安装 ON 产物到 $WORK/prefix-on"
cmake --install "$(win "$ON_BUILD")" --prefix "$(win "$WORK/prefix-on")" \
  2>&1 | tee "$WORK/install-on.log"
[ -f "$WORK/prefix-on/lib/cmake/firefly/FireflyFindProtobuf.cmake" ] \
  || die "安装包缺少 FireflyFindProtobuf.cmake（消费侧 Protobuf 回退不可用）"

build_and_run "$WORK/pkg-firefly" "find_package + firefly::firefly" "$ON_RUN_PATH" -- \
  -DCMAKE_BUILD_TYPE=Debug "${VCPKG_ARGS[@]}" \
  -DCMAKE_PREFIX_PATH="$ON_CONSUME_PREFIX" \
  -DFIREFLY_CONSUME_MODE=package -DFIREFLY_TARGET=firefly

build_and_run "$WORK/pkg-core" "find_package + firefly::core（无 NNG）" "$ON_RUN_PATH" -- \
  -DCMAKE_BUILD_TYPE=Debug "${VCPKG_ARGS[@]}" \
  -DCMAKE_PREFIX_PATH="$ON_CONSUME_PREFIX" \
  -DFIREFLY_CONSUME_MODE=package -DFIREFLY_TARGET=core

# ---------------- 2) add_subdirectory 消费（BUILD_TESTING=OFF） ----------------
build_and_run "$WORK/subdir-firefly" "add_subdirectory + BUILD_TESTING=OFF" "$ON_RUN_PATH" -- \
  -DCMAKE_BUILD_TYPE=Debug "${VCPKG_ARGS[@]}" \
  ${ON_DEPS_PREFIX:+-DCMAKE_PREFIX_PATH="$ON_DEPS_PREFIX"} \
  -DFIREFLY_CONSUME_MODE=subdirectory \
  -DFIREFLY_SOURCE_DIR="$(win "$ROOT")" \
  -DFIREFLY_TARGET=firefly

# BUILD_TESTING=OFF 的两个可观察结论：不查 protoc、不注册测试。
# 只认 Firefly 自己的缓存项 `PROTOC_EXE:<TYPE>=`。裸 `grep PROTOC_EXE` 会命中
# CMake 自带 FindProtobuf 写入的 `Protobuf_PROTOC_EXECUTABLE`（名称里含
# PROTOC_EXE 子串），走系统包的 Linux 环境因此把已通过的构建判成失败。
subdir_build="$WORK/subdir-firefly"
if grep -qE '^PROTOC_EXE:[^=]+=' "$subdir_build/CMakeCache.txt"; then
  die "BUILD_TESTING=OFF 仍查找了 protoc（CMakeCache 出现 PROTOC_EXE:<TYPE>=）"
fi
tests_count="$(ctest --test-dir "$(win "$subdir_build")" -N 2>/dev/null | grep -cE '^ *Test #[0-9]+' || true)"
[ "$tests_count" -eq 0 ] || die "BUILD_TESTING=OFF 仍注册了 $tests_count 个测试"
printf '  BUILD_TESTING=OFF：未查找 protoc，未注册测试\n'

# ---------------- 3) OFF（无 NNG）安装 + 消费 ----------------
if [ "$SKIP_OFF" = "0" ]; then
  [ -n "$OFF_BUILD" ] && [ -d "$OFF_BUILD" ] || die \
    "找不到 OFF 构建目录（用 --off-build 指定，或先跑 scripts/verify.sh 的 OFF 路径）"
  [ -d "$DEPS" ] || die "找不到无 NNG 依赖前缀：$DEPS（可设置 FIREFLY_DEPS_DIR）"
  if find "$DEPS" -iname '*nng*' -print -quit | grep -q .; then
    die "依赖前缀含 NNG 残留，不能用于无 NNG 消费验证：$DEPS"
  fi

  log "安装 OFF 产物到 $WORK/prefix-off"
  cmake --install "$(win "$OFF_BUILD")" --prefix "$(win "$WORK/prefix-off")" \
    2>&1 | tee "$WORK/install-off.log"

  # 只给非 NNG 依赖前缀 + OFF 安装前缀，且显式禁用 NNG 包查找：
  # 包配置若仍 find_dependency(nng)，本步配置会失败。
  OFF_RUN_PATH="$DEPS/debug/bin:$DEPS/bin:$BASE_PATH"
  build_and_run "$WORK/pkg-off" "find_package（NNG OFF，无 NNG 依赖）" "$OFF_RUN_PATH" -- \
    -DCMAKE_BUILD_TYPE=Debug \
    -DCMAKE_PREFIX_PATH="$(win "$DEPS");$(win "$WORK/prefix-off")" \
    -DCMAKE_DISABLE_FIND_PACKAGE_nng=TRUE \
    -DFIREFLY_CONSUME_MODE=package -DFIREFLY_TARGET=firefly

  if grep -q "nng_DIR" "$WORK/pkg-off/CMakeCache.txt" 2>/dev/null; then
    die "OFF 包配置在消费侧查找了 nng 包"
  fi
  printf '  OFF 消费：未查找 nng 包，运行期 PATH 不含 NNG\n'
else
  log "已跳过 OFF 安装消费（--skip-off）"
fi

log "安装与下游消费门禁通过"
printf '  ON 安装前缀 ：%s\n' "$WORK/prefix-on"
printf '  OFF 安装前缀：%s\n' "$WORK/prefix-off"
