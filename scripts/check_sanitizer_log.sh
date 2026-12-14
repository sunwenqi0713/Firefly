#!/usr/bin/env bash
# sanitizer 报告扫描：阻断门禁的第二道网。
#
# `halt_on_error=1` 已经让「报告 → 进程非零退出 → ctest 红」，但退出码不是可靠
# 信号：子进程崩溃被父进程忽略（跨进程用例的 Python 驱动自己判定子进程结果）、
# 测试框架把 abort 记成断言失败再正常退出，都能让红变绿。日志里的报告行才是
# 事实，所以 ctest 跑完再扫一遍日志。
#
# 用法：bash scripts/check_sanitizer_log.sh <日志文件> [...]
#   命中报告 → 打印 file:line 与前后的定位行，以 1 退出；
#   没命中   → 打印扫描了几个文件，以 0 退出；
#   文件不存在 → 以 2 退出。门禁里「日志根本没生成」不能算通过，
#               但在 CI 上要和「前面的步骤没跑到测试」区分开，由调用方先判存在性。
set -uo pipefail

if [ "$#" -eq 0 ]; then
  echo "usage: check_sanitizer_log.sh <log> [...]" >&2
  exit 2
fi

# 只认四种运行时的终局行。ASan 的 SUMMARY 与 UBSan 的 runtime error 都是
# 报告本体，不是注释里提到的字符串；工具名大小写与官方输出一致。
pattern='ERROR: AddressSanitizer|ERROR: LeakSanitizer|ERROR: HWAddressSanitizer|ERROR: MemorySanitizer|WARNING: ThreadSanitizer|SUMMARY: (Address|Leak|HWAddress|Memory|Thread|Undefined)Sanitizer|runtime error:'

hits=0
for f in "$@"; do
  if [ ! -f "$f" ]; then
    echo "找不到日志：$f" >&2
    exit 2
  fi
  while IFS= read -r line; do
    printf '%s\n' "$line"
    hits=$((hits + 1))
  done < <(grep -anE "$pattern" "$f" | head -20 | sed "s|^|$f:|")
done

if [ "$hits" -gt 0 ]; then
  printf '::error::sanitizer 报告 %d 行（上方为 file:line，完整栈见 artifact 里的日志）\n' "$hits"
  exit 1
fi

printf 'sanitizer 报告扫描：%d 个日志，0 命中\n' "$#"
