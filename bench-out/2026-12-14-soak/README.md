# 启停 soak 留档（2026-12-14）

`firefly_bench_soak` 的第一份实测结果：反复建拆端点（`endpoints` 段）与反复建拆
实例（`instances` 段），每轮拆完后取资源快照。

## 环境

| 项 | 值 |
| --- | --- |
| OS | Windows 10.0.26300 |
| CPU / 核数 | AMD Ryzen 7 8845HS w/ Radeon 780M Graphics / 16 |
| 编译器 | MSVC 194435209 |
| Protobuf / NNG | 6.33.4 / 1.11.0 |
| `build-release` | Release + NNG（基线） |
| `build-mem` | Debug + 内存后端（**对照，非基线**：Debug 的绝对值和内存占用不可跨构建比较） |

## 复跑

```bash
PATH="build/vcpkg_installed/x64-windows/bin:$PATH" \
  build-release/firefly_bench_soak --rounds 200 --endpoints 4 \
  --json bench-out/2026-12-14-soak/nng-release-endpoints-instances.json

PATH="build-mem/vcpkg_installed/x64-windows/debug/bin:$PATH" \
  build-mem/firefly_bench_soak --rounds 200 --endpoints 4 \
  --json bench-out/2026-12-14-soak/memory-debug-endpoints-instances.json
```

`--rounds 200 --endpoints 4` 在 Release/NNG 上约 2 分 7 秒；内存后端 Debug 约 8 秒。

## 结果

两段各 200 轮，每轮 4 个通道（4 读者 + 4 写者）各发 10 条并做一次 RPC：
**送达 8000/8000、RPC 成功 200/200，两段全部 200 轮无掉帧**。

| 段 | 后端 | create_ms | teardown_ms | RSS 斜率 | 线程数 | 句柄数 |
| --- | --- | --- | --- | --- | --- | --- |
| endpoints | NNG Release | 9 → 5 | 136 → 112 | +2.4 KiB/轮 | 40 → 40 | 195 → 201（首轮补平后不再变） |
| instances | NNG Release | 242 → 225 | 99 → 100 | +0.5 KiB/轮 | 40 → 40 | 201 → 201 |
| endpoints | memory Debug | 1 → 1 | 1 → 1 | +2.5 KiB/轮 | 1 → 1 | 93 → 93 |
| instances | memory Debug | 53 → 53 | 0 → 0 | +3.2 KiB/轮 | 1 → 1 | 93 → 93 |

读法：**线程数与句柄数全程不动**，说明每一轮的端点、实例、接收线程、监听 socket
都被完整回收；RSS 的每轮增长来自堆未立即归还（分配器驻留），且末段增量在衰减
（memory Debug `endpoints` 段：前 200 轮 +212 KiB、后 200 轮 +125 KiB 量级），
不构成持续线性泄漏。

## 这份数据顺带修掉的问题

首轮测量（同一台机器、`--endpoints 4`、内存后端 Debug、200 轮）的 RSS 斜率是
**+11.7 KiB/轮**，且严格随端点数放大（1 通道 4.9 KiB/轮 → 8 通道 19.6 KiB/轮）。
原因是端点在实例上登记的停/停完钩子与回调等待点只在**实例关停**时才清扫，正常
销毁的端点会把条目一直留到下次关停——长寿命实例（默认域 `firefly::Init()` 那种）
反复建拆动态通道时，内存随"曾经建过的端点数"单调增长。

改成"登记返回令牌、销毁时按令牌注销"之后，同配置降到 **+2.5 KiB/轮**（4.7 倍），
线程与句柄仍保持全程不变。回归依据是 ON 构建 `ctest -j6` 54/54 通过，加上这份
留档的斜率对照；按既有口径不给趋势设 CI 阈值（见 docs/guides/benchmarks.md §5、§6）。
