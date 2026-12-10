# 已知差距与设计定位

本文件是限制清单的**唯一权威位置**。其它文档只允许一句话摘要并链接到本文件对应条目。

分两类：**待闭合的契约缺口**（有收口标准，修完即删行；编号不复用）；**G6–G12 是明确的设计定位或环境约束**（不计划修复，改动前需先改 ADR）。已闭合的 G1（Follower 对账删除）、G2（数据后端兼容过滤）、G3（发现阶段共用预算）、G4（构建依赖边界）与 G14（实例级装配与独立关停，见 [ADR-0010](../decisions/0010-instance-scoped-runtime-domains-and-drain.md)）已按规则删行。

## 一、待闭合的契约缺口

| # | 位置 | 目前可观察的行为 | 收口标准 |
| --- | --- | --- | --- |
| G5 | 运行时 schema 协商 | 无版本协商；两端需自行保持 protobuf 字段兼容 | 若引入协商：定义版本字段位置、缺失版本时的默认行为与不兼容时的失败码 |
| G13 | 注册记录的持久化与假死主实例 | 连接归属清理已闭合：主实例按 REP 连接回收登记方断开后残留的记录（见 [contracts.md](contracts.md) §6）。剩余两点：①没有持久化/快照，全进程重启丢失全部记录；②主实例"假死"（进程存活但端口仍占）无法被接管——接任依赖端口独占，[ADR-0011](../decisions/0011-registry-lease-and-false-dead-primary.md) 已决定**暂不引入租约**，用外部监督兜底 | 若要重启恢复：定义快照落盘时机、恢复时的记录归属与陈旧判定。若要接管假死：先满足 ADR-0011 的三个前置条件（可复现场景、schema 协商已闭合、能写双主防护用例），按"只读判定 → 允许抢占 → 记录级租约"的顺序推进 |
| G15 | NNG requester 的收帧方式 | 成功路径靠**定时等待**发现响应：`Exchange` 用非阻塞 `nng_recv` 轮询，没拿到就 `cv.wait_for` 一个切片（`kPollSliceMs = 20`）再看，因此每次同步调用至少付一个切片。Windows 上定时等待的实际粒度是 ~13–28 ms（`wait_for(1ms)` 实测 13.4 ms、`wait_for(20ms)` 实测 28.2 ms），所以本机同步 RPC 的 p50 落在 30–53 ms、单客户端 qps 落在 19–36，与负载大小无关——见 [benchmarks.md](../guides/benchmarks.md) 的「延迟数字怎么读」。这不是序列化或业务处理耗时，读基线时不能当成分位上限 | 把收帧改成事件驱动：专用线程阻塞在 `nng_recv`（或 `nng_aio` 完成回调）再唤醒等待者，等待方不再轮询；发送侧同样不该用切片等 `EAGAIN` 消退。收口需给出同一台机器同矩阵的 p50 前后对照，且关停唤醒（`rpc_timing_test::shutdown_releases_inflight`）、关停刷出窗口（`contracts.md` §7 最后一帧不丢）两条用例不回归 |

## 二、设计定位与环境约束

| # | 项目 | 结论 |
| --- | --- | --- |
| G6 | 内存后端的范围 | 进程内共享总线，**不与 NNG 或其它进程互通**。定位为契约测试与无 NNG 构建验证，非生产推荐。跨进程线兼容由 NNG 后端与 `interop_helper` 覆盖 |
| G7 | 关停的级联范围 | **信号级联，编程接口不级联。** `firefly::Shutdown()` 只置进程标志：不关闭端点 socket、不停端点线程，回调仍可能触发，端点须单独 `Shutdown()`/析构后再 `Clear()`。`Runtime::Shutdown()` 只在**本实例**内做两段式关停（`stop` → 排空 → `shutdown`），不波及别的实例；进程级信号是"进程要走"，因此级联驱动全部活实例。见 [contracts.md](contracts.md) §1 与 §2.1 |
| G8 | QoS 协商、背压与 mps 限流 | 只有统计，没有机制。`QosProfile::mps` 与 `QosProfile::reliability` 已标注 `[[deprecated]]`：前者从未实现限流，后者两种取值行为相同（均为尽力投递），二者都不产生效果，下一个次版本移除。单条消息尺寸另有硬上限（见 [contracts.md](contracts.md) §4），但那不是背压 |
| G9 | 跨进程同名端点冲突与请求幂等去重 | 未实现。同名服务跨进程可共存；有副作用的请求需业务自带幂等键 |
| G10 | Registry 回调持锁派发、`RuntimeConfig` 外部装配 | 未实现。Watch 回调在派发锁内执行，因此禁止重入 Registry |
| G11 | 二进制 ABI | 无稳定 ABI 承诺。源码级 `[[deprecated]]` 兼容已提供；返回类型变更即 ABI 不兼容，真正的二进制灰度需版本化 soname |
| G12 | 新生产后端与 NNG 进程互通 | 需要共同线上协议或桥接，当前未实现。`backend` 字段可用于过滤不兼容地址（与 G2 相关） |

## 三、测试环境的已知抖动

| # | 现象 | 处置 |
| --- | --- | --- |
| EV1 | `cross_pubsub_legacy_to_new` 在 `ctest -j6` 高负载下偶发 follower registry REQ 3 秒超时、缺 `LEGACY_PUB_OK` | `scripts/verify.sh` 只对这类失败做最多 3 次有限重试并留日志，其它失败立即报错。**不得**通过放宽断言或删除用例"修绿" |
| EV2 | 同一 OFF 构建目录在不同 `CMAKE_PREFIX_PATH` 间反复重配，会让静态库归档与可执行文件来自不同轮次产物（`backend_contract_memory` 稳定 SegFault） | `verify.sh` 把 OFF 构建目录与依赖前缀绑定，换前缀即换目录；全新目录稳定通过 |
| EV3 | `signal_shutdown_test` 只在 POSIX 构建，Windows 没有可移植的「向子进程发送 Ctrl+C」路径；Windows 由 `shutdown_test` 覆盖 API 语义 | Windows 作业跑 `shutdown_test`，Linux 作业跑 `signal_shutdown_test`，两边都不得用放宽断言代替 |
| EV4 | Windows 头文件依赖跟踪依赖 `VSLANG=1033`：`cl.exe` 输出语言变化会让 Ninja 丢失 `/showIncludes` 前缀 | `scripts/check_header_deps.sh` 以 `ninja -t deps` 的实际记录验收；CI 的 Windows 作业构建后必跑 |
| EV5 | `callback_contract_test` 曾在全量运行中出现进程级崩溃，未留调用栈，根因未定位 | 该用例的固定 sleep 已改为有界条件等待（回调未到达就重发，而不是再等几百毫秒）；若再出现按崩溃处理：保留 ctest 日志与 core，先排除用例自身的时序假设。**不得**用放宽断言或删除用例「修绿」 |
| EV6 | `backend_contract_nng` 偶发 Writer 绑定失败，早期日志没有原始 NNG 错误码 | 现在 Bind 失败会把 NNG 错误与地址回读串写进 `message`；复现时先看该字段区分端口占用与后端故障。单次复测连续通过不构成已修复 |

## 维护规则

- 修掉一条缺口：删除该行，并在同一 PR 更新 [contracts.md](contracts.md) 的对应断言与登记新测试。
- 新增一条限制：在本文件加行，同时在引入处（指南或契约）加一句链接，不重复描述。
- 把 G 编号挪作它用或复用时，必须检查全仓库引用：`grep -rn "known-gaps.md" docs/`。
