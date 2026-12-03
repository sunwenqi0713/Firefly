#!/usr/bin/env bash
# 把构建 / 测试日志里的关键行打成 GitHub Actions 注记（::error::），
# 使运行页的 Annotations 直接可读，不必下载需要认证的 artifact 才能看到首错。
#
# 用法：bash scripts/ci_annotate.sh <日志文件> [<日志文件> ...]
# 在 `if: failure()` 的步骤里调用；不做判定，也不改变失败状态。
set -uo pipefail

# 只挑能定位问题的行：配置失败、找不到依赖、CTest 的失败清单与汇总、
# Windows 上「测试进程根本没起来」的两种表征。
pattern='CMake Error|Could not find|The following tests FAILED|^[[:space:]]*[0-9]+ - .*(Failed|Timeout)|tests passed|tests failed|STATUS_DLL_NOT_FOUND|0xc0000135|error:'

# GitHub 每步最多接受 10 条同类注记，超出会被静默丢弃，因此自行封顶并提示。
max=10
count=0

for f in "$@"; do
  [ -f "$f" ] || continue
  while IFS= read -r line; do
    if [ "$count" -ge "$max" ]; then
      printf '::error::注记已达 %d 条上限，其余见 artifact 里的完整日志\n' "$max"
      exit 0
    fi
    printf '::error::%s: %s\n' "$(basename "$f")" "$line"
    count=$((count + 1))
  done < <(grep -aE "$pattern" "$f" | head -20)
done

if [ "$count" -eq 0 ]; then
  echo "日志中没有匹配到关键行（共检查 $# 个文件）"
fi
exit 0
