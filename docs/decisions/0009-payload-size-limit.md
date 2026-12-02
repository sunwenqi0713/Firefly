# ADR-0009: 单条消息负载固定上限，超限在应用层可预判失败

- **状态**：Accepted
- **日期**：2026-12-02
- **决策者**：架构 owner、Core owner
- **关联代码**：`include/firefly/common/types.h`、`src/core/{writer,reader,service,client}_core.cc`、`src/backends/nng/transport.cc`
- **取代**：—

## 背景

此前负载尺寸没有上限：

- **发送侧没有可预判的失败。** 一条超大消息照样被序列化、拷贝、交给传输层；PUB 无应答，写端拿不到任何信号，只有读端内存被吃满时才知道出事。
- **接收侧先分配再判断。** NNG 的接收路径按对端声称的长度分配缓冲，没有任何本地上界；恶意或误配置的对端可以只发一个长度字段就让进程分配巨量内存。
- **Observe 队列乘以深度。** 缓存按 `depth` 保留最近若干条，单条无上限时最坏占用是 `depth × 无穷`，无法给出容量规划。
- **统计里没有尺寸口径。** `EndpointStats` 只有收发/丢弃/积压，看不出"被尺寸挡掉了多少"，也没有历史缓存是否被截断的计数。

## 决策

**决定：应用层对单条消息负载设定固定上限 `kMaxPayloadBytes`（8 MiB），两个后端共用同一条检查；NNG 另在传输层加分配前硬上限。**

边界：

1. **口径是负载，不是帧。** 上限作用于 protobuf 序列化后的字节数。Pub/Sub 无帧头，传输层看到的就是负载本身；RPC 响应帧多 8 字节 `FFRP` 头，因此 RPC 方向的传输层接收上限是 `kMaxPayloadBytes + 8`。0 字节（全默认消息）始终合法。
2. **默认值 8 MiB。** 覆盖常见图像/点云类消息，同时把单端点最坏内存限制在 `depth × 8 MiB`；`depth` 由使用者按业务设定，容量因此可算。当前不提供按端点配置的开关——引入配置会让"同一份代码在两种后端行为一致"这条契约变成按配置分叉，收益不抵成本；需要更大消息时应先评估内存与传输预算，再以 ADR 调整本常量。
3. **发送侧可预判失败。** `Writer::Write` 返回 `WriteStatus::kMessageTooLarge`，`Client::SendRequest` 返回 `ErrorCode::kMessageTooLarge`，都不进入传输层；超限请求不占请求队列槽位、不消耗调用方预算、服务端执行次数为 0。
4. **响应超限换成错误帧。** 服务端序列化后超限的响应不发原负载，而是回一条 8 字节、不带负载的 `kMessageTooLarge` 帧：既能让调用方立刻拿到确定原因，也不会让对端因超限帧被丢弃而等到超时。
5. **接收侧双保险。** Core 在交付前再判一次尺寸（后端无关，超限帧不交付、只计入 `oversize`）；NNG 后端另有 `NNG_OPT_RECVMAXSZ` 在**分配之前**丢弃超额帧，设置后立即回读校验，失败即让建端失败，不静默降级。
6. **统计口径只写能观测的。** `EndpointStats` 新增 `oversize`（Firefly 看得见的超限：发送侧拒绝 + 接收侧丢弃）、`evicted`（被 depth 挤出的条数）、`history_capacity`（生效 depth）。传输层自己丢掉的帧本进程不可见，因此不计入 `oversize`——这一点写进字段注释，避免被当成端到端丢包率。
7. **新错误码不破坏旧端。** `kMessageTooLarge` 显式取 `100`，落在旧值域 `0..kTransport` 之外，既有码的线上数值不变；旧版收到 100 判帧非法并映射为 `kSerialization`。
8. **顺带标注无效字段。** `QosProfile::mps` 与 `QosProfile::reliability` 标注 `[[deprecated]]`：前者从未实现限流，后者两种取值行为相同。保留一个次版本的迁移窗口。

## 后果

- **正面**：超限成为调用方可处理的返回值，而不是内存事故；接收路径在最坏情况下有可算的内存上界；`depth × 上限` 给容量规划一个明确的公式；统计能回答"被尺寸挡了多少条""历史缓存满到什么程度"。
- **负面 / 成本**：8 MiB 是固定值，超过它的合法业务必须改协议（分片/外置存储）。8 MiB 的边界用例要在两个后端各跑一次，测试内存峰值约 40 MiB（实现与断言里各留一份），这是可接受的代价。跨版本混跑时旧客户端把超限响应看成 `kSerialization`，排障需要知道这条映射。
- **如何验证仍被遵守**：`message_size_test`（双后端，恰好等于上限、超一个字节、0 字节、RPC 两个方向）、`fake_transport_test`（直接向总线注入超限帧，验证 Core 守卫与计数）、`receive_limit_test`（真实 NNG，验证丢弃发生在传输层且连续超限后可恢复）、`stats_test`（`evicted`/`history_capacity` 精确计数）、`registry_contract_test::stats_counters`（注册中心计数）。
