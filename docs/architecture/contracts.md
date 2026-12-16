# 行为契约

本文是「现在能不能这样改」的权威依据。每条断言都对应可运行的测试（见附录 A）；无法被代码验证的内容不属于本文，应写入 [known-gaps.md](known-gaps.md) 或 ADR。

## 1. 资源所有权

| 对象 | 所有者 | 停止与释放 |
| --- | --- | --- |
| Node | `CreateNode()` 返回的 `unique_ptr` | 析构时关闭其持有的 Reader，随后释放进程内节点名 |
| Reader | Node 的读者表持有强引用，调用者也可持有 | `DeleteReader()` 在锁内标记删除、锁外停止 Reader，完成后释放名称。回调可在关闭等待期间查询 Node |
| Writer、Service、Client | 调用者持有强引用，Node 仅保存用于查找与查重的弱引用 | 由端点自身 `Shutdown()`、释放最后一个外部引用或对应 `DeleteXxx()` 触发清理 |
| Reader / Service 的 Core | 公开端点持有，启动成功后进入运行期保活 | 每个 Core 持有后端端点与注册句柄；关闭时停止循环、唤醒收发、等待工作线程退出、注销。创建失败时回滚已取得资源 |
| RPC 请求 | Client Core 的队列与请求表管理状态，调用者持有 future/句柄 | 终态只兑现一次。取消句柄通过弱引用定位原 Core；重建客户端后旧句柄无法取消新 Core 的请求 |

节点名在进程内查重。端点名查重以 **Node、端点角色、逻辑名称**为范围。跨进程同名服务可共存。

**并发创建同名端点只有一次成功。** 查重与占位在同一临界区内完成，创建成功后再落表；因此在「查重 → 初始化 → 落表」窗口内到达的同名请求不会一起成功，而是返回 `kDuplicate`。落表前释放占位，落表后名字即可被 `DeleteXxx()` 或最后一个外部引用释放所回收。

**`firefly::Shutdown()` 只置进程标志，不级联关闭端点。** 应用需自行停止端点再调用 `Clear()`；该限制见 [known-gaps.md](known-gaps.md) G7。实例级入口（`Runtime::Shutdown()`）同样不级联到别的实例，但它**会**按实例收敛自己的端点，见 §2.1。

## 2. 启动与关停次序

1. `Init()` 引导默认依赖。NNG Registry 在首次发现操作时启动。Writer 与 Service 先取得监听地址再登记，Reader 先独立登记再建立 Watch。Worker 启动失败时，已建立的监听、注册与订阅须回滚。
2. 停止 Reader 或 Service：先阻止接收循环继续运行，调用角色 `Close()` 唤醒阻塞操作，再等待非当前工作线程退出并解除发现关系。若在自身回调线程上触发关闭，跳过等待自身的步骤，循环在回调返回后退出。
3. Client 关闭：停止接纳，以 `kCancelled` 兑现全部排队与在途请求（每条只兑现一次），关闭适配器唤醒仍在 `Exchange` 里的 I/O，再等待执行者退出。关停不等待在途请求自然到期，因此也不受发现查询与传输等待支配。
4. 全局 `Shutdown()` 触发进程级信号；应用用端点级关闭控制已有通信，随后调用 `Clear()`。全局清理重置默认发现并等待已登记的 Reader 与 Service 的在途回调。释放资源后要停止后续派发，应先关闭相应端点。
5. `Init()` 安装进程级信号处理。Windows 用 `SetConsoleCtrlHandler`；POSIX 用 `SIGINT`/`SIGTERM`，处理器**只**向非阻塞 self-pipe 写通知字节，由普通线程读出后置关停标志并级联排空全部活实例（语义见 §2.1），因此信号可在任意线程到达而不触发加锁。重复信号是幂等的。`Clear()` 停止读取线程但保留处理器；这期间到达的信号被丢弃，下一次 `Init()` 启动时清空，不会让新一代运行时立刻处于关停态。管道创建、读取线程或 `sigaction` 安装失败时 `Init()` 返回 false 且不安装处理器，保持默认终止语义。

### 2.1 实例作用域与有界排空

**域是隔离与生命周期的单位。** `RuntimeOptions` 给出域名与一对发现地址；同名域在一个进程内只能绑定一对地址，第二次用不同地址创建同名域直接失败（`Runtime::Create` 返回 `kInvalidConfig`，`message` 指明冲突）。两个进程把**不同**域名指到同一对地址时，后到的那个进程在第一个端点创建处失败：`kInvalidConfig`，`message` 指明该地址属于哪个域。**两条路径都不得静默加入对方的发现中心**——发现端口被另一个域占着时，本实例永远无法在那里服务，重试没有意义。域上下文（发现中心）按**显式租约计数**共享：每个 `Runtime` 持有一份租约，归零时才 `Clear()` 并释放发现端口——不能依赖 `shared_ptr` 引用计数，因为 Node 与端点也持有同一个 registry。空域名是「默认域」，`Init()`/`Clear()` 是它的门面，签名不变。

**关停四态不可逆**：`kRunning → kStopping → kDraining → kStopped`。

- 进入 `kStopping` 的瞬间起，本实例内四个 `Create*` 与 `Node` 的端点工厂一律 `kNotReady`；已在途的请求与回调照旧跑完。
- **两段式端点关停**：`stop`（停止接单、不 join、保持应答路径可用）→ 排空 → `shutdown`（注销记录、释放端口、关 socket）。原因是 `join` 会等卡在用户 handler 里的线程，而 handler 不可中断。
- **只排空可排空回调**：RPC handler 有调用方在等回复，属 drainable；订阅回调没有等待方，不参与排空（否则关停被拖长到预算上限）。排空等待覆盖「handler + 应答发出」整段，而不是 handler 返回即返回。
- **预算是绝对截止时间，只能缩短**：`Shutdown()` 幂等，多次调用取 `min(已有截止, now + 新预算)`，卡住的 handler 不能靠后来者续命。到期即进入 `kStopped`，不等 handler。
- **回调内触发关停不等自己**：handler 里调用 `Shutdown()` 会跳过排空等待（当前栈就是它自己），否则必然耗到预算。
- **编程接口不级联，信号级联**：`Runtime::Shutdown()` 与 `Clear()` 只收敛目标实例（`Clear()` 收敛默认域实例），进程标志与别的实例不受影响。进程级信号是「进程要走」，因此级联驱动全部活实例，并且共享同一绝对截止时间，总耗时约等于最慢的那个 handler 而不是实例数 × 预算。
- **存活句柄的确定答案**：实例关停后 `Writer::Write()` 返回 `kTransportError`（先判关停再判有无订阅者）、`Client::SendRequest()` 与全部 `Create*` 返回 `kNotReady`、`Reader` 回调不再派发。

最小使用示例见 [`examples/runtime_domain.cpp`](../../examples/runtime_domain.cpp)：两个域各一个实例（关停互不影响）、同域两实例的预算内排空、以及关停后存活句柄的返回码。

## 3. 并发与执行位置

| 执行位置 | 约束 |
| --- | --- |
| Reader / Service 自有线程 | 同一端点回调串行。业务异常在 Reader 记日志，在 Service 映射为服务失败。避免在回调中等待依赖本回调结束的操作 |
| Client I/O 线程 | 同步与异步请求共用同一执行者。请求表、队列与请求终态分别保护，兑现动作在内部锁外执行。NNG 适配器直接在该执行者线程上阻塞收发（预算经 socket 超时选项下发，见 §7），不再为 requester 另起线程 |
| 兼容异步回调重载 | 每次调用可启动一个等待线程，future 就绪后触发回调。该回调有独立线程与对象生命周期，调用者负责所捕获对象的存续 |
| Registry Watch | 回调在发现派发锁内执行，须快速返回且不得重入 Registry。`Unwatch()` 返回后该订阅停止派发 |

后端跨线程关闭能力与公开端点的线程安全范围是两件事：即使 `RpcRequester::Close()` 能唤醒阻塞 I/O，调用方仍须按公开 Client 契约协调 `Shutdown()`、析构与同一 Client 上的发送调用。

## 4. 发布订阅与送达语义

```mermaid
sequenceDiagram
    participant W as Writer
    participant D as Registry
    participant B as 传输后端
    participant R as Reader
    W->>B: 绑定发布端点
    W->>D: 登记通道和地址
    R->>D: 登记 Reader 并 Watch
    D-->>R: 交付 Writer 地址快照
    R->>B: 更新订阅连接
    W->>D: 检查通道订阅记录
    W->>B: 发送 Protobuf 字节
    B-->>R: 收到消息
    alt 回调模式
        R->>R: 解码并串行派发
    else Observe 模式
        R->>R: 缓存最近 depth 条
    end
```

**`Write` 的四个结果。**

| 结果 | 含义 |
| --- | --- |
| `kAccepted` | 消息已交给本地传输层。**不代表对端收到**：默认 PUB/SUB 无 ack、无重传、无持久化 |
| `kNoSubscriber` | 发现层当前没有匹配的订阅记录，消息未发送 |
| `kQueueFull` | 适配器报告本地发送窗口已满，消息未发送 |
| `kSerializationError` | 序列化失败，消息未发送 |
| `kMessageTooLarge` | 序列化后负载超过上限（`kMaxPayloadBytes`），消息未发送 |
| `kTransportError` | Writer 未初始化或已关停，或底层传输失败 |

**尺寸上限。** Pub/Sub 与 RPC 共用同一条应用层上限：**序列化后的 protobuf 负载**不得超过 `kMaxPayloadBytes`（默认 8 MiB），0 字节（全默认消息）合法。口径不含 Firefly 自己的协议头——Pub/Sub 没有帧头，RPC 响应帧多 8 字节 `FFRP` 头，因此 RPC 方向的传输层接收上限是「负载上限 + 8」。判定发生在两个后端共用的应用层，后端切换不改变契约：超限的 `Write` 返回 `kMessageTooLarge` 且不进入传输层；超限的请求不占用请求队列槽位，服务端执行次数为 0；超限的响应由服务端改回一条不带负载的 `kMessageTooLarge` 帧，调用方立即拿到确定原因。接收侧另有守卫：超过上限的帧不交给回调、不进 Observe 队列，计入 `EndpointStats::oversize`。NNG 后端还会在**分配之前**用传输层硬上限（`NNG_OPT_RECVMAXSZ`）丢弃超额帧；订阅端、RPC 请求端与 RPC 响应端三条接收路径都设了这个上限，这类帧在本进程不可见，因此不计入统计。对 RPC 调用方而言，对端在传输层丢掉一条超限响应的表现是**传输失败**，而不是 `kMessageTooLarge`——后者只由 Firefly 服务端的应用层尺寸检查产生，两者不得混为一谈。取固定值而非按端点配置的理由见 [ADR-0009](../decisions/0009-payload-size-limit.md)。

**顺序。** 同一 Writer 的多次 `Write` 按调用顺序进入本地队列；跨 Writer、跨进程、跨订阅者的到达顺序不作保证。需要顺序时由业务在消息体携带序号并在接收端重排。

**观测。** `HasReader()` / `HasWriter()` 查询发现状态，发现记录可能早于传输连接就绪；需要首次投递确认时，应用应自行设计就绪握手。Observe 模式缓存最近 `depth` 条，满时移除最旧：`EndpointStats` 用 `queue_depth`（实时积压）与 `history_capacity`（生效 depth）给出覆盖率，用 `evicted` 精确累计被挤出的条数（含 `SetHistoryDepth` 主动收缩时移除的）。淘汰不进 `dropped`，`dropped` 只统计回调返回 `kDropped`。`MessageContext.sequence` 是读端本地接收序号，`receive_time` 取自单调时钟；因此统计值不能用于计算端到端丢包率。

## 5. RPC 请求状态与失败语义

```mermaid
stateDiagram-v2
    [*] --> Queued: 接纳请求（确定绝对 deadline）
    Queued --> Starting: 执行者取得请求
    Queued --> Done: 排队到期 / 排队中取消
    Starting --> Sending: CommitSend（唯一提交点）
    Starting --> Done: 发现阶段取消
    Sending --> Done: 响应或失败
    Sending --> Done: 本地取消（远端可能已执行）
    Done --> [*]
```

同步请求等待内部 future；异步请求返回带 ID、future 与取消操作的句柄。每个 Client 队列最多保留 **64 条待取请求**，另有一条可由执行者处理。入队时确定唯一的绝对 deadline：排队到期由**独立的到期线程**在该时间点兑现 `kTimeout`，与执行者是否被前一条请求占住无关；执行者出队后重算剩余预算，再查询服务，`CommitSend` 之后调用 `Exchange()`。Requester 用同一绝对时间点计算连接、发送、接收的剩余预算。Responder 交给 Core 的 `ReplyToken` 对应本次请求，完成后由原 Responder 消费。

| 事件 | 调用方结果 | 对端执行边界 |
| --- | --- | --- |
| 排队期间到期 | future 以 `kTimeout` 兑现，按 deadline 兑现 | 该请求跳过传输 |
| 排队期间取消获胜 | future 以 `kCancelled` 兑现 | 该请求跳过传输 |
| `kStarting`（发现阶段）取消获胜 | future 以 `kCancelled` 兑现 | `CommitSend` 失败，**后端发送次数为 0** |
| 提交点处预算已耗尽 | `kTimeout` | 该请求跳过传输 |
| 进入 `kSending` 后取消 | future 以 `kCancelled` 兑现，迟到结果被丢弃 | 服务端可能已执行。提交点已越过，本地不再阻止发送 |
| `Exchange` 等待响应超时或连接失配 | `kTimeout` 或映射后的传输错误 | 远端执行结果可能未知。NNG 在失配后重建请求 socket；内存后端用每请求响应对象隔离结果 |
| 发现查询在预算内未返回 | `kTimeout` | 该请求跳过传输 |
| 发现层不可达或响应无法解析 | `kTransport` | 该请求跳过传输 |
| 当前服务无记录 | `kServiceNotFound` | 该请求跳过传输 |
| 队列已满 | `kQueueFull` | 该请求被拒绝 |
| 请求负载超过上限 | `kMessageTooLarge` | 该请求跳过传输（未占队列槽位） |
| 收到合法响应 | 成功值或响应携带的业务错误码 | 只兑现当前请求一次。帧格式或解码失败返回 `kSerialization` |

**时间边界。** `CommitSend` 是唯一提交点：之前的取消保证服务端 0 次执行；之后只能结束本地等待，远端结果未知。排队到期不依赖执行者进度，因此传入的 timeout 就是调用方的等待上限。发现查询接收与建连、发送、接收**同一条绝对 deadline**（`IRegistry::Query(kind, name, backend, deadline)`），预算在发现阶段由其自行裁决，因此调用方的 timeout 同时也是发现阶段的硬上限；发现查询不返回、注册中心不可达、服务确实不存在这三种结果分别映射到 `kTimeout`、`kTransport`、`kServiceNotFound`，不得互相折叠。后端接入须保留响应关联与绝对预算传递。有副作用的请求应使用幂等键或明确的重试策略。

**重发与重试边界。** 传输层**不自动重发**：适配器在创建请求侧 socket 时关闭后端的重发机制（NNG 的 `REQ_RESENDTIME` 设为 0）。req0 默认会在重发周期到期或对端断连时再发一次同一个请求，那会让一次调用二次进入服务端 handler，而 Firefly 不要求业务幂等。因此一次 `SendRequest` 至多投递一次；`kTimeout` 只表示本地没在预算内等到响应，服务端可能已经执行、也可能从未收到。框架不做重试，需要重试的业务须自带幂等键或明确的重试策略。

**响应尺寸。** 服务端序列化后超过 `kMaxPayloadBytes` 的响应不会按原样发出：Core 把它换成一条**不带负载**的 `kMessageTooLarge` 帧（帧头 8 字节，一定能发出），并把这次超限计入 `Service::Stats().oversize`。调用方因此拿到确定原因，而不是等到自己的预算耗尽；请求本身算作已执行，业务不应据此重放。

**关停。** `Client::Shutdown()` 先以 `kCancelled` 兑现全部排队与在途请求（每条只兑现一次），再关闭适配器唤醒仍在 `Exchange` 里的 I/O，最后等待执行者退出；不等待在途请求自然到期。

**服务可用性。** `ServiceIsReady()` 与 `WaitForService()` 基于发现记录。发起调用时 Client 重新查询并使用结果的第一条服务地址；有记录只表示服务可被发现，连接与调用结果由随后的 `Exchange` 决定。

## 6. 端点发现与一致性

发现键为 `kind + name`，记录包含 `id`、`kind`、`name`、`backend`、`address`。注销使用注册返回的独立 ID。同一键允许多条记录；Reader 即使没有监听地址也单独登记。地址是数据传输的输入，由对应后端解释。

默认 NNG 组合使用 Primary 与 Follower：第一个绑定发现地址的进程提供 REP 查询与 PUB 变更广播，其余进程用 REQ 查询并经 SUB 接收变更。Follower 首次 Watch 从 Primary 主动取得快照，并用本地修订记录保护查询期间已收到的变更。

- 同一发现键的快照与增量应在有序派发域交付。查询开始后已观察到的更新或注销优先于旧快照。定期对账（3 秒）以主实例的权威快照**双向**对账：补上漏广播的新增，并移除远端已不存在的记录；只有「查询成功」才具权威性，查询失败（超时/不可达）保留本地记录等下一轮。
- `Query()`、`Has()`、Watch 快照与就绪判定使用**同一** `backend` 规则：Core 以自己的数据面后端标识（`IEndpointFactory::BackendName()`）注册记录，并在查询、存在性判断与订阅时按同一标识过滤；空串表示不过滤。因此同名但后端不兼容的端点既不参与就绪判定，也不会被选为连接目标，而 `Watch` 只把本后端的地址交给 `UpdatePublishers`。旧记录缺 `backend` 时由 Registry 按自身默认后端补齐，同名后端的新版 Core 仍能看见旧版进程注册的端点。
- `Query()` 返回三态结果：`kOk` 表示 `records` 是权威快照（可以为空），`kTimeout` 表示 deadline 之前没拿到结果，`kUnavailable` 表示注册中心不可达或响应无法解析。调用方必须区分「成功但没有记录」与「查询失败」；非主实例的远端查询按剩余预算设置 REQ 收发超时，不留用上一次的更短值。
- `Clear()` 清理默认发现的记录与订阅，之后重新初始化可重启默认依赖。内存 Registry 可见范围限于进程内。数据端点绑定回环地址，发现 REP/PUB 地址由 `FIREFLY_DISCOVERY_REP_URL`、`FIREFLY_DISCOVERY_PUB_URL` 配置（后者只控制发现地址）。
- Primary/Follower 角色可在运行中切换。Follower 每 1 秒用 `QLIST` 探活，连续 3 轮不可达即尝试抢占发现端口；抢到即接任 Primary，抢不到（端口仍被占）按 1/2/4/8 秒退避重试。**仲裁依据是端口独占**：同一时刻只有一个进程能 `listen` 成功，所以不需要 epoch 或租约；旧 Primary 若仍存活，端口不会释放，Follower 只会一直退避。探活失败本身不改动本地记录。
- 接任后要补上注册缺口。Follower 记住本进程登记过的 ID，探活从失败恢复到成功时把这些记录**原样重发**给当前 Primary（每 30 秒再兜底一次）。Primary 侧「同 `id` 且 `kind/name/address/backend` 全同」的 `REG` 是空操作（返回原 id、不改表、不广播、不计数），因此重同步可重复执行。镜像记录不会被本进程认领，重同步只发送自己登记的记录。
- 主实例按 **REP 连接归属**回收记录：经 `REG` 到达的记录记住发它的连接；连接断开（对端进程退出、崩溃或关闭 Registry）时只回收归属仍在该连接上的记录，并派发 Watch 变更与 `R|` 广播。主实例自己登记的记录没有连接归属，不参与回收。重复登记会把归属更新到新连接：旧连接的断开事件若**晚到**，归属已不匹配，不会误删；若**先到**，记录会按同 `id` 立即重建，该键仍连续可用。连接 id 被复用时，更早一代的断开事件按事件代际丢弃。事件队列溢出时放弃该轮回收（宁可残留，不误删），`Stats().reclaimed` 可观测。**不提供持久化与租约**：全进程重启会丢失全部记录；主实例"假死"（进程存活但端口仍占）无法被接管。见 [known-gaps.md](known-gaps.md) G13。

## 7. 传输契约

面向适配器的不可打折项（完整声明见 [endpoint_api.h](../../include/firefly/detail/endpoint_api.h)、[transport.h](../../src/core/transport.h)、[registry.h](../../src/core/registry.h) 与 [injection.h](../../src/core/injection.h)）：

- `Deadline` 是 `steady_clock` **绝对时间点**。`Exchange` 在连接、发送、接收每个阻塞点**之前**重算剩余预算，任一步耗尽即 `kTimeout`；不得把传入值再加一次超时，也不得各步骤共用一次算出的剩余毫秒数。NNG 后端把每次重算出的剩余预算直接作为 socket 超时选项（`SENDTIMEO` / `RECVTIMEO`）下发并就地阻塞在收发调用上，等待由数据到达或关停唤醒；不再把等待切成固定短切片轮询。**超时语义是下界保证**：`kTimeout` 不得早于绝对截止时间兑现；唤醒可因系统计时粒度与超时后的连接重建延后（NNG 定时器、内存后端 `wait_until` 与排队到期线程同受约束；Windows 计时粒度约 15.6 ms，NNG 超时后重建 req socket 另有约 16–22 ms 开销，同机 Release 实测分布见 [benchmarks.md](../guides/benchmarks.md) 的超时唤醒精度小节），成功路径不经过定时器。调用方不得依赖毫秒级精确的截止时刻，需要严格上限时应在业务层留余量或主动取消。见 [known-gaps.md](known-gaps.md) G16。
- 一次 `Exchange` **至多投递一次**：不得启用承载协议自身的自动重发（NNG req0 的 `REQ_RESENDTIME` 须设为 0）。重发会让同一次调用二次进入服务端 handler，破坏"取消只影响本地等待"与"每次调用只执行一次"的可预期性。
- `UpdatePublishers` 收到**当前地址全集**：适配器自行去重、建连、断开已移除地址；重复传入同一集合必须是 no-op；空串地址忽略。
- `ReplyToken` **不透明**：只有虚析构函数，具体类型留在适配器内。Core 只把 `Receive` 产出的 `unique_ptr` 原样交给 `Reply`（或让它在超时路径析构）。
- 四角色的 `Close()` 都**幂等且可跨线程调用**：返回后任何阻塞 I/O 已被唤醒并以 `kClosed` 结束；此后新调用立即返回 `kClosed`（含 `RpcResponder::Reply()`，两个后端一致）。
- **已经写出的最后一帧不许被关停吞掉。** NNG 关闭 socket 会取消该 pipe 上挂起的读，内核于是以 RST 而非 FIN 中止连接，对端尚未取走的已收数据被一并丢弃——调用方看到的是传输错误而不是业务结果。应答端因此在关停前给最近一次应答留一个**有限的刷出窗口**并保留该窗口：对端阻塞在收帧上、帧到达即被唤醒取进用户态，窗口不再由"对端轮询粒度"推出，现取 20 ms 的保守下限（spike 实测 Windows 回环上对端延迟至 200 ms 才收帧仍无丢失）；窗口按「最近一次应答的时刻」计算剩余时间，空闲已久的关停不付这份代价。
- 所有后端错误**必须收口**到 `TransferStatus`（`kOk/kTimeout/kClosed/kWouldBlock/kIoError/kInvalidArgument`）。后端专有错误码（如 `NNG_EAGAIN`）不得跨过适配器边界。
- 载荷是**字节串**：Pub/Sub 为序列化后的 protobuf，RPC 为 `FFRP` 帧。适配器不解析业务内容，也不解析响应帧里的业务 `ErrorCode`。
- 接收方向有**分配之前的硬上限**：订阅端、RPC 请求端与 RPC 响应端三条接收路径，都在建立任何 listener/dialer 之前设置 `NNG_OPT_RECVMAXSZ`（订阅端为负载上限，RPC 两端为负载上限 + 帧头），设置后立即回读校验，不一致或设置失败都让**建端失败**，不得静默降级为"不限"。这样对端声称要发一个巨大消息时不会被本进程分配；被丢弃的帧在接收侧不可观测，因此不计入 `EndpointStats::oversize`。
- `Bind` 由后端选择本地监听地址：NNG 绑定 `tcp://127.0.0.1:0`，回读监听器的实际端口，再以 `tcp://127.0.0.1:PORT` 写回。回读不可解析时**先关闭监听器**再失败，不得把 `:0` 或未解析串交给发现层。地址格式仍是「不透明串」，发布/查询/拨号契约不变。
- `Bind` 失败时通过 `error` 出参给出具体后端错误（含传输错误码），Core 把它拼进 `Result::message`；成功时不得改写 `error`。

## 8. 错误映射

| 适配器返回 | Writer 路径 | Client 路径 |
| --- | --- | --- |
| `kWouldBlock` | `kQueueFull` | `kQueueFull` |
| `kClosed` | `kTransportError` | `kNotReady` |
| `kTimeout` | — | `kTimeout`（预算耗尽或传输等待超时） |

实例进入关停后不再触碰传输：`Writer::Write()` 先判实例/端点关停再判有无订阅者，因此返回 `kTransportError` 而不是 `kNoSubscriber`；`Client::SendRequest()` 与新建端点在 `kStopping` 起返回 `kNotReady`；同实例内尚未提交的请求以 `kCancelled` 兑现。

RPC 响应解码失败走 `kSerialization`；业务错误由响应帧携带的 `ErrorCode` 表达，与传输错误严格区分。`kCancelled` 是本地终态，不进入协议帧。

**新增码的线上兼容。** 响应帧的 status 字段直接承载 `ErrorCode` 的整数值，所以既有码的数值不得改变。`kMessageTooLarge` 显式取 `100`，落在旧值域 `0..kTransport` 之外：新版按该码解出；旧版只接受 `0..kTransport`，看到 `100` 判为帧非法并映射为 `kSerialization`——这是为旧端定义的映射，不会把错误当成业务成功。跨版本混跑时，超限响应在旧客户端上表现为 `kSerialization`。

## 9. 消息 schema 演进

Pub/Sub 与 RPC 请求携带 Protobuf 字节，零字节也是合法消息（全默认消息）。单条负载不得超过 `kMaxPayloadBytes`（默认 8 MiB），口径与协议头的区分见 §4「尺寸上限」。保持既有字段号与字段类型，删除字段时保留编号（`reserved`）。运行时暂无 schema 版本协商，两端需自行保持兼容，见 [known-gaps.md](known-gaps.md) G5。

## 附录 A：契约 → 守护测试

改动下列任一行为时必须同步修正对应测试；测试用例名即定位入口。

| 契约 | 守护测试 |
| --- | --- |
| 释放最后一个 Service 引用后服务注销、线程退出、旧客户端无法调用 | `concurrency_contract_test::service_release_stops_old_client`、`endpoint_lifecycle_test` |
| `Shutdown()` 与析构共用幂等清理路径，且可在回调线程内调用而不自 join | `concurrency_contract_test::service_shutdown_on_callback_thread`、`shutdown_test`、`lifecycle_regression_test` |
| 回调内并发 `GetReader()` 时 `DeleteReader()` 能返回，删除后可重建 | `concurrency_contract_test::reader_delete_with_concurrent_get` |
| 排队期间取消或到期，服务端执行次数为 0 | `concurrency_contract_test::rpc_queued_cancel_and_expiry`、`request_cancel_test` |
| 每个请求只兑现一次；队列满以 `kQueueFull` 明确失败 | `concurrency_contract_test::rpc_settle_once_queue_full_stale_handle`、`concurrency_contract_test::rpc_queue_full` |
| Client 销毁或重建后，旧 `RequestHandle::Cancel()` 返回 false | `concurrency_contract_test::rpc_settle_once_queue_full_stale_handle`、`request_cancel_test` |
| 同步与异步共用有界队列与单 I/O 执行者；绝对 deadline 覆盖发现/连接/收发 | `concurrency_contract_test`、`backend_contract_test::absolute_deadline`、`rpc_timing_test::queued_deadline_settles_on_time`、`rpc_timing_test::discovery_timeout_settles_budget` |
| 发现阶段共用同一预算：查询超时 → `kTimeout`，不可达 → `kTransport`，空快照 → `kServiceNotFound`，三者都不提交发送 | `rpc_timing_test::discovery_timeout_settles_budget`、`rpc_timing_test::unavailable_maps_to_transport`、`rpc_timing_test::empty_snapshot_is_service_not_found`、`follower_query_budget`（真实 NNG 主实例不回复） |
| 提交点之后建连/收发超时映射为 `kTimeout`，且只兑现一次 | `rpc_timing_test::connect_timeout_maps_to_timeout` |
| 每次调用至多投递一次（后端不自动重发）；超时后 handler 仍在跑不重复执行，迟到响应不串到下一次调用 | `rpc_reconnect_test`（真实 NNG，`rpc_slow_service_no_duplicate` 段） |
| 服务销毁后同名重建，同一 Client 重新发现并调用成功 | `rpc_reconnect_test`（`rpc_service_restart` 段） |
| 提交点之前的取消不产生任何后端发送 | `rpc_timing_test::cancel_before_commit_no_send`、`lifecycle_regression_test`、`backend_contract_test::cancelled_request` |
| 关停唤醒在途 I/O，且每条请求只兑现一次 | `rpc_timing_test::shutdown_releases_inflight`、`concurrency_contract_test::rpc_settle_once_queue_full_stale_handle`、`request_cancel_test` |
| 超时后到达的响应不得污染下一条请求 | `backend_contract_test::late_response_isolation`、`response_matching` |
| 四角色 `Close()` 幂等、可跨线程唤醒阻塞 I/O；此后返回 `kClosed` | `backend_contract_test::close_and_deadline`、`fake_transport_test` |
| 同步往返不等固定等待切片：收发阻塞由数据到达直接唤醒，最短一次往返远低于切片量级 | `backend_contract_test::roundtrip_not_poll_bound`（旧轮询实现最短 ≥ 20 ms 必红） |
| 响应与请求一一对应，`ReplyToken` 不跨请求复用 | `backend_contract_test::response_matching` |
| 同一端点的回调串行；不同端点可并行 | `backend_contract_test::callback_order`、`callback_contract_test` |
| 同键多记录、按 `backend` 过滤、按独立 `id` 注销 | `registry_contract_test::multi_record_and_backend_filter`、`discovery_test` |
| 两个同通道 Reader 分属不同 Node，删一个不影响另一个 | `registry_contract_test::two_readers_isolated_deletion` |
| Reader 启动后新增 Writer 能被最终发现 | `registry_contract_test::writer_added_after_reader_starts` |
| Watch 一致初始快照与后续完整快照；`Clear()` 后迟到注销为 no-op 且可重启 | `registry_contract_test`、`clear_wait_test`、`discovery_test`、`lifecycle_regression_test` |
| 漏掉注销广播后，定期对账以权威空快照移除过期记录；查询失败时保留本地记录 | `follower_reconcile_delete`、`follower_reconcile_query_fail`（`tests/contract/follower_reconcile_test.cpp`） |
| 并发创建同名端点只有一次成功，其余返回 `kDuplicate`；释放后可重建 | `duplicate_test`（`concurrent_duplicate`） |
| 广播帧字段转义：名称含 `\|` 与 `\` 时按原样落表，且不终止发现线程 | `follower_reconcile_escaped_name` |
| 注册失败不留线程或监听器 | `registry_contract_test::register_failure_no_residual`、`creation_failure_test` |
| 启动顺序恒为 Bind → Register → 启动工作线程 | `registry_contract_test`、`fake_transport_test` |
| 同一份契约测试在内存与 NNG 两种组装下都通过 | `backend_contract_memory`、`backend_contract_nng`（同一 `tests/contract/backend_contract_test.cpp`） |
| 公共头不泄漏后端实现；Core 不含 NNG 符号 | `no_leak_check`（`tools/check_no_leak.py`）、`header_check` |
| 消费方只能包含 `include/` 下的公共头，`src/` 不进入 INTERFACE include | 配置期 `firefly_assert_public_includes()`；`header_check` 与示例仅用公共 include 编译 |
| 旧版进程与新版进程双向 Pub/Sub 与 RPC 互通 | `cross_pubsub_legacy_to_new`、`cross_pubsub_new_to_legacy`、`cross_rpc_legacy_to_new`、`cross_rpc_new_to_legacy` |
| 数据端点由操作系统分配端口：发布地址可拨号、端口互不重复、释放后可重新监听 | `port_allocation_test` |
| `Bind` 失败带后端错误细节；回读不可解析（含 `:0`）时不发布地址 | `port_allocation_test` |
| POSIX 信号只做异步信号安全通知；信号路径级联关停全部活实例——等待只在所有实例停在 `kStopped` 之后返回；重复信号与 `Clear()` 后重新 `Init()` 都能再次等待关停；卡住的 handler 由排空预算兜底（等待在预算附近返回，不陪它耗到自然结束） | `signal_shutdown_test`（仅 POSIX 构建：`sigint_then_sigterm`、`repeated_signals`、`drain_budget_bound`） |
| 同名不同后端的端点并存时，注册、查询、快照、就绪判定与 RPC 选路使用同一后端规则 | `backend_filter_test`（ON/OFF 双后端） |
| 尺寸上限按负载字节数判定：恰好等于上限可投递、空消息合法、超一个字节即拒且不发 | `message_size_test`（ON/OFF 双后端：`exact_limit_delivered`、`empty_payload_delivered`、`one_byte_over_rejected`） |
| RPC 请求超限本地拒绝（服务端 0 次）；响应超限改回错误帧，调用方拿到 `kMessageTooLarge` | `message_size_test`（`rpc_request_over_limit`、`rpc_response_over_limit`） |
| 接收侧守卫：超限帧不交付、不计入 `recv`，只计入 `oversize`，端点仍可用 | `fake_transport_test`（直接向总线注入超限帧） |
| NNG 在分配之前丢弃超额帧：Core 守卫看不到它，且连续超限后链路可恢复 | `receive_limit_test`（真实 NNG 原始 PUB 注入超限帧） |
| RPC 两条接收路径同样在传输层丢弃超额帧：服务端不进入 handler 且 `oversize` 不涨；客户端拿到传输失败而非 `kMessageTooLarge`；两侧随后都仍能正常收发 | `receive_limit_test`（原始 REQ 直推超限请求、原始 REP 回超限响应） |
| 历史缓存覆盖的精确计数：`evicted` 每次挤出加 1，`history_capacity` 等于生效 depth | `stats_test`、`registry_contract_test::stats_counters` |
| 注册中心计数：注册/注销/查询结局/派发次数可观测，`Clear()` 后归零 | `registry_contract_test::stats_counters`（ON/OFF 双后端） |
| 公开 target 自带 `cxx_std_17`，Protobuf 按 CONFIG → MODULE 回退，安装后 `find_package` 与 `add_subdirectory` 都能消费 | `scripts/check_install.sh` + `tests/downstream`（构建门禁，非 CTest） |
| 同名域只能绑一对发现地址；不同域的记录互不可见，且同名通道/服务的**数据面**也不交叉（发布不跨域、请求只落到本域服务） | `domain_isolation_test`（`TestIsolation`、`TestEndpointIsolation`）、`cross_domain_pair`（跨进程） |
| 两个域被指到同一对端口时，后到者以 `kInvalidConfig` 明确失败并报出该地址属于哪个域（不静默加入对方发现中心），先到者的记录与主实例身份不受影响 | `cross_domain_clash`（跨进程） |
| 实例关停不波及别的实例与进程标志；关停期拒绝新建；重复关停幂等且不延长预算 | `runtime_shutdown_test::TestIndependentInstances`、`TestRejectWhileStopping` |
| 已进入 handler 的请求在预算内跑完并回复；预算耗尽时关停按时返回，同实例调用方以 `kCancelled` 结束 | `runtime_shutdown_test::TestDrainRepliesWithinBudget`、`TestBudgetExhausted` |
| 回调内触发关停不死锁，且关停后的应答不再送出 | `runtime_shutdown_test::TestShutdownFromCallback` |
| 关停后存活句柄的确定答案；实例独占的发现端口在关停后释放 | `runtime_shutdown_test::TestHandleAfterShutdown`、`TestPortReleasedAfterShutdown` |

测试分组、运行命令与跨进程端口约定见 [guides/testing.md](../guides/testing.md)。

## 附录 B：变更本文件的规则

- 任何一条行为语义变化都必须同时改本文与对应测试，并在同一 PR 内完成（见 [guides/documentation.md](../guides/documentation.md) 5.1）。
- 若变化源于一个可逆之外的决策，先补 ADR，再改本文；ADR 写理由，本文只写现状。
- 本文禁止出现提交号、批次号、Issue/PR 号与审查人。
