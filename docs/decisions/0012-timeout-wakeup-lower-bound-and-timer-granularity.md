# ADR-0012: 超时唤醒维持下界保证，不引入高精度定时器

- **状态**：Proposed（草案，待评审）
- **日期**：2026-12-16
- **决策者**：架构 owner、Core owner
- **关联代码**：`include/firefly/service/client.h`、`src/core/client_core.cc`、`src/backends/nng/transport.cc`、`src/backends/memory/transport.cc`、`benchmarks/bench_timeout.cpp`
- **关联文档**：[known-gaps.md](../architecture/known-gaps.md) G16、[contracts.md](../architecture/contracts.md) §7、[benchmarks.md](../guides/benchmarks.md)「超时/截止路径的唤醒精度」
- **取代**：—

## 背景

RPC 调用方传绝对 deadline，现状语义是**下界保证**：`kTimeout` 不早于截止时间兑现，但不承诺
多快醒来。到期由三条路径实现：

1. **Client 排队到期**：`ClientCore::ExpiryLoop` 用 `std::condition_variable::wait_until`
   对排队请求兑现 `kTimeout`，不经过 I/O 执行者。
2. **内存后端在途等待**：`MemoryRequester::Exchange` 与接收侧都在 `cv.wait_until(deadline)`
   上阻塞。
3. **NNG 后端在途等待**：剩余预算四舍五入为毫秒后通过 `SENDTIMEO` / `RECVTIMEO` 下发，
   线程就地阻塞在 NNG 调用上，由数据到达或定时器唤醒。

限制是平台的：

- Windows 默认计时粒度约 15.6 ms，`wait_until` 与 NNG 定时器都受它影响；Linux 计时粒度
  小得多，但同样不是实时保证。
- NNG 的阻塞调用没有外部可取消句柄；要提前打断只能另建定时器线程或回到切片轮询，
  这与 G15「就地阻塞、不切片轮询、不新增线程」的方向冲突。
- `req0` 在 `nng_recv` 超时后不能在同一 socket 上继续接收（再次调用返回 `NNG_ESTATE`），
  请求又已经发出、重发会重复执行，因此超时即标记连接失配，下一次调用重建 socket 并
  承担其固定开销（`nng_close` 约 16–22 ms）。
- 调用方已有精确控制手段：`RequestHandle::Cancel()` 可撤销在途或排队请求。

同机 Release 实测（每预算 100 样本，全部 `kTimeout`、`early=0`，详见 benchmarks.md）：

| 路径 | p50 | 尾部 / 最大 | 构成 |
| --- | --- | --- | --- |
| NNG `queue` | 1.1–9.0 ms | 尾部 10.7–14.9、最大 23.8 ms | 排队到期线程 + 等待粒度 |
| NNG `wait` | 20.5–31.5 ms | 尾部 30.6–40.9、最大 48.6 ms | NNG 定时器 + 超时后重建 req socket |
| 内存 `queue` / `wait` | 0.2–9.2 ms | 尾部 10.2–18.0、最大 22.9 ms | 共用 `wait_until`，只有粒度影响 |

进程内 `timeBeginPeriod(1)` 对照对 NNG `wait` 无可测改善（p50 20.7–30.4 ms、最大 46.6 ms），
对 `queue` 与内存 `wait` 的小预算有部分改善但不单调。

## 决策

**决定：维持 `kTimeout` 的下界语义，不引入库内高精度定时器或切片轮询，也不在库内调用
`timeBeginPeriod`；把唤醒延后作为可量化的环境约束登记在 G16。**

边界：

1. **只保证不早于截止时间。** 不引入上界承诺。实际返回时刻 = 截止时间 + 平台计时粒度
   + 后端唤醒/失配处理开销；调用方需要毫秒级严格上限时应留余量，或用
   `RequestHandle::Cancel()` 主动撤销。
2. **不调用进程级计时器 API。** 库不调用 `timeBeginPeriod` / `timeEndPeriod` 等改变宿主
   进程全局状态、影响功耗与其它组件的接口；`--high-res` 仅存在于基准工具，用于对照实验。
3. **不切片轮询、不新增定时器线程。** 维持 G15 的就地阻塞模型；`ClientCore::ExpiryLoop`
   仍是唯一的排队到期线程。
4. **NNG 超时即结束本次交换。** 收到 `kTimeout` 后标记连接失配、返回 `kTimeout`，
   未到 deadline 时短 yield 补足；不在超时后重试 `nng_recv`，也不重发已发出的请求。
   重建 socket 的成本归入下一次调用。
5. **内存后端与 `ExpiryLoop` 继续用 `wait_until`。** 不替换为忙等或高精度等待循环。

## 后果

- **正面**：模型简单可预测；库不改变宿主进程的计时器设置；线程数与 CPU 行为不随超时
  路径变化；与 G15、单 I/O 执行者和 `kCancelled` 语义一致；调用方有明确文档可依据。
- **负面 / 成本**：Windows 上超时样本可能晚到约 11–23 ms（NNG `wait` 叠加重建成本可达
  约 49 ms）。需要更紧上限的业务必须自己留余量或主动取消，库不替它兜底。
- **中性**：测试与基准只断言下界（`early=0`、`waited >= budget`），上界断言保留宽余量
  并注明含粒度与调度；`bench_timeout --high-res` 作为实验开关保留，不进入默认路径。
- **如何验证仍被遵守**：`rpc_timing_test`、`backend_contract_test::absolute_deadline`
  校验下界；`requester_close_wakes_exchange`、`roundtrip_not_poll_bound` 防止回退到
  轮询；`bench_smoke` 校验 `firefly_bench_timeout` 输出计数与 `early=0`；评审改动时
  拒绝在 `src/` 与 `include/` 出现 `timeBeginPeriod` 或新增切片轮询循环。

## 备选方案

| 方案 | 未采纳原因 |
| --- | --- |
| 库内默认调用 `timeBeginPeriod(1)` | 改变宿主全局计时器行为，影响功耗与其它组件；实测对 NNG `wait` 无改善，只对部分 `queue`/内存样本有效 |
| 自建高精度定时器 / 切片轮询 | 需新增线程或放弃就地阻塞，直接违背 G15；且数据未显示对 NNG `wait` 的收益足以抵消成本 |
| 聚焦超时后重建 req socket 的开销 | 不解决计时粒度；且请求已发出、`req0` 状态机要求失配重建，仍可作为独立优化另行立项，不阻塞本决策 |
| 把 `kTimeout` 改成「尽力而为」并去掉下界 | 会破坏调用方对截止时间的依赖；下界语义已被测试与契约固定，且实测全部满足 |

## 修订记录

| 日期 | 变更 | 原因 |
| --- | --- | --- |
| 2026-12-16 | 初稿（Proposed） | 基于 G16 第 0 步实测与 `req0` 超时修复 |
