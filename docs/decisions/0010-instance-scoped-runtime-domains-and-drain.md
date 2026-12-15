# ADR-0010: 实例级装配与所有权决定通信域隔离与有界排空

- **状态**：Accepted
- **日期**：2026-12-08
- **决策者**：架构 owner、Core owner、后端 owner
- **关联代码**：`include/firefly/init.h`、`include/firefly/runtime.h`（新增）、`src/runtime/{init.cc,runtime.cc}`、`src/core/{injection.h,shutdown_manager.h,instance_state.h,transport.h,registry.h}`、`src/backends/nng/{injection.cc,registry.cc,registry.h}`、`src/backends/memory/{injection.cc,registry.cc,transport.cc}`、`tests/integration/run_interop_pair.py`
- **取代**：—

## 背景

装配、地址与关停三件事今天都只有一个作用域：整个进程。

1. **装配只有一份。** `detail::BootstrapDefaultInjection()` 把端点工厂与默认 Registry 写进单个 `g_default_ctx`；`DefaultRegistry()` 是函数内 `static shared_ptr`，`discovery::Registry` 是进程单例（`instance()` + 静态 `Configure(rep_url, pub_url)`），地址在首次发现操作前设定，之后冻结。
2. **地址只能整进程覆盖。** 唯一公开手段是环境变量 `FIREFLY_DISCOVERY_REP_URL` / `FIREFLY_DISCOVERY_PUB_URL`。`init.h` 注里提到的 `detail::ConfigureDiscovery()` 实际位于私有头 `src/core/injection.h`，消费者取不到——该行注释本身不成立。
3. **关停只有进程级。** `ShutdownManager` 单例同时持有进程关停标志、节点名表与在途回调等待点，`Clear()` 把三者一并清空。没有「停掉一个实例、其余照常」的入口，`firefly::Shutdown()` 只置标志（G7）。
4. **内存后端按名字索引，表是进程级静态。** `memory/transport.cc` 的 `pub_channels` / `rpc_endpoints` 以逻辑名为键，`memory/registry.cc` 的 `records_` 同理。同进程两套同名通道会互相串台。
5. **现有注入点能换实现，不能表达域。** `CreateNode(name, ns, ctx)` 可替换端点工厂与 Registry，但 `InjectionContext` 定义在私有头，且 `registry` 字段默认仍是那个单例；没有任何对象表示「这条通道属于哪个域」。
6. **回收路径已具备实例化条件。** 每个端点持有自己的注册句柄，断连即按连接归属回收；Registry 可 `Stop()` 后重建。也就是说隔离所需的机制在数据面已经存在，缺的只是「谁拥有它们」这一层。

后果是同机多组进程（并行测试、多租户、一台机器上的两个产品）只能共享一个发现中心；任一组件要独立退场就得连带整个进程。这两件事是同一个缺口的两面：**缺少「实例」这级所有权**。

## 决策

**决定：引入实例级装配单元 `firefly::Runtime`，由它拥有域上下文（域标识与冻结的发现地址）、节点名表、在途回调等待点与关停状态；`Init/Clear` 退化为默认实例的门面，默认域与现有调用签名不变。**

边界：

1. **公开面只加三样东西**：`RuntimeOptions{domain, discovery_rep_url, discovery_pub_url}`、`Runtime`（`Create` / `CreateNode` / `Shutdown` / `WaitForStopped` / 状态查询 / `domain()`）、以及签名保持不变的 `Init/OK/IsShutdown/Shutdown/WaitForShutdown*/Clear`。后端选择**不进**公开 `options`：内存后端仍只经私有注入进入（测试用），不把「运行时换后端」变成公开承诺。`Clear()` 等价于「默认实例 `Shutdown` 到 `kStopped`，随后允许重新 `Init()`」，其它实例不受影响。
2. **域 = 名字 + 一对冻结地址。** 解析在实例创建时完成并冻结，此后不可改。默认域：显式 `options` > 环境变量 > 37221/37222（与今天一致）。命名域：显式 `options` > 名字派生，`REP = 37600 + 2*(fnv1a64(domain) % 400)`、`PUB = REP + 1`，覆盖 37600–38399。命名域**忽略** `FIREFLY_DISCOVERY_*`：否则一个环境变量会把所有域指到同一个端口，正是要防的静默混域。空域名等价于默认域：与 `Init()` 的默认实例共享同一个发现中心，但关停彼此独立。
3. **命名域的地址必须成对**：两个都给、或两个都不给（走派生）；只覆盖一个 → `kInvalidConfig`。默认域保留今天「各自独立覆盖」的宽松语义——进程内只有一个默认域，不存在两个域共用一条广播通道的可能。
4. **域隔离靠「各有一个发现中心」，不靠记录字段。** `EndpointRecord` 与线上记录格式**不变**，不新增 domain 字段；两个域就是两个 Registry 实例、两组端口、两张表。域标识是**隔离标识，不是安全边界**：同机任何进程都能加入任何域，它只防误连，不做认证。
5. **域标识随每条请求携带，不做独立握手往返。** REP 请求可在现有首行之前多一行 `DOMAIN <name>`；默认域**不发**该行，因此旧从实例与旧主实例完全不受影响。主实例只接受声明域与自身相同的请求，不匹配时回一条可区分的错误，对端以 `kInvalidConfig` 失败并带上「该端口属于哪个域」。命名域的主实例**拒收**无声明请求：旧从实例连到命名域会立即失败，而不是静默加入。
6. **同域的发现中心按引用共享，最后一个实例释放时才停。** `discovery::Registry` 从单例改为可实例化对象，进程内按域名维护 `shared_ptr` 表。实例 A 关停不影响同域的 B；最后一个实例停下时停 Registry 并释放端口，让别的进程可以接任——端口独占仍是唯一的接任仲裁。
7. **`Runtime::Create` 不要求先调 `Init()`。** 它内部幂等地完成进程级初始化（日志、调度、关停管理器），与实例数量无关；`Init()` 仍是同一入口的薄封装，因此两种用法不会产生两套引导路径。
8. **关停是带绝对截止时间的四态机**：`kRunning → kStopping → kDraining → kStopped`。进入 `kStopping` 时 `CreateNode`/`CreateXxx` 一律 `kNotReady`；未开始的 RPC 请求立即以 `kCancelled` 兑现（不占用预算）；Pub/Sub 不再派发新消息，已入队未派发的计入 `dropped`。排空只为「有调用方在等回复」的路径存在：订阅者没有等待方，把预算花在它身上只会拖长关停。
9. **实例关停不碰进程标志。** `Runtime::Shutdown` 只置该实例自己的停止标志；收发循环的退出条件是「实例标志 ∨ 进程标志」。直接复用 `ShutdownManager` 的进程标志会让关实例 A 连带停掉 B，这是本次改造最容易写错的一处边界。
10. **已进入 handler 的 RPC 在剩余预算内跑完并回复**，响应路径保持可用直到排空结束。预算耗尽即转 `kStopped` 并关闭端点，但**状态块按引用保留**：仍在跑的 handler 继续运行，它使用的内部状态直到最后一个句柄释放才回收。此时回复不再发出，跨进程调用方按自己的 deadline 得到 `kTimeout`，同进程调用方在 `kStopping` 就已拿到 `kCancelled`。用户 handler 不可中断，这是有意选择。
11. **默认预算 2 秒，只能缩短不能延长。** 无参 `Shutdown()` 与信号路径都用 `kDefaultDrainBudget = 2s`；重复调用幂等，取 `min(已有截止, now + 新预算)`。不允许延长：一个卡住的 handler 不该靠后来者反复续命，把释放无限推后。
12. **回调内触发关停不等待自己。** 线程局部标记指出「当前线程正在本实例的回调里」；该情况下 `Shutdown` 只推进状态、兑现待完成请求后返回，`WaitForStopped` 立即返回 false；等待交给外部线程或进程门面。
13. **关机后的存活句柄给确定答案**：`Write → kTransportError`、`SendRequest → kNotReady`、`CreateXxx`/`DeleteXxx → kNotReady`，回调不再触发。端点各自持有状态块的 `shared_ptr`，因此「实例已 `kStopped`、端点仍存活」是合法状态，不会悬垂。
14. **信号路径级联，编程接口不级联。** `SIGINT`/`SIGTERM`（经既有 self-pipe）置进程标志后，对**所有**存活实例并发发起 `Shutdown`，共享同一绝对截止时间；`WaitForShutdown*` 等到「标志已置且全部实例到达 `kStopped` 或截止」。`firefly::Shutdown()` 保持只置标志，因为程序内调用常被用来安排关停顺序。G7 按这一区分改写：信号 = 进程要走，级联；API = 我要自己控制，不级联。
15. **节点名查重范围从「进程」改为「实例」。** 默认实例仍是全进程唯一，行为不变；不同实例可同名。日志补域与实例短标识，端点诊断标识不变。
16. **内存后端与 NNG 对称**：`records_`、`pub_channels`、`rpc_endpoints` 三张表移入域上下文，不在键里拼域前缀——拼前缀会把域泄漏进别处的键格式，清理时还得按前缀扫描。

**不做**：IPC 传输、跨域路由（域按定义不相通）、域的身份认证与授权、记录持久化与租约（G13）、按域配置 QoS。

## 后果

- **正面**：同进程可跑互不相通的通信域，并行测试与多租户不再共用一个发现中心；一个组件能独立退场而不牵连其它实例；关停有了可观测的阶段、确定的错误码与可算的预算；关闭后残留的注册记录与端口不再依赖「进程被杀 + 连接回收」兜底。
- **负面 / 成本**：`discovery::Registry` 去单例波及 `Registry::instance()` 9 处、静态 `Configure` 2 处、两份 `injection.cc`、内存后端三张表与测试里的注入构造，约 15–20 个文件；公开签名不变，但这是一次内部边界重划。线协议多一条可选首行，需要为「旧从实例连命名域」和「新从实例连旧主实例（默认域）」各留一个用例，直到旧主实例不再需要支持。语义变更两处：信号从「只置标志」变成「级联排空」，`WaitForShutdown*` 在信号路径上从立即返回变成最多等到预算；`signal_shutdown_test` 里「信号后端点仍可收发」的断言必须改写，发布说明要写明。状态块按引用保留意味着「关停返回」不等于「内存已归还」，卡住的 handler 能让状态块活到进程结束——比悬垂好，但排障需要「未退出回调」计数。
- **中性**：`detail::InjectionContext` 仍在私有头，只从「全局默认」变成「实例持有」；测试注入写法不变。域派生端口占用 37600–38399，与默认端口、全部用例端口都不重叠；但只有 400 个槽位，同机同时使用约 20 个命名域时碰撞概率已接近一半。碰撞的表现是两个域**互相拒收**（各自拿到 `kInvalidConfig` 与对方域名），不是静默混域；长期部署多个域应改用显式地址。
- **如何验证仍被遵守**：
  - `runtime_domain_test`：同进程两域，同名通道的 Pub/Sub 与 RPC 互不可见；派生端口确定性；成对覆盖校验；默认域不发 `DOMAIN` 行。
  - `cross_domain_pair`：两进程不同域、同通道名，互不发现；两域映射到同一端口时以 `kInvalidConfig` 明确失败且发现保持隔离。
  - `runtime_shutdown_test`：A 关停时 B 仍可创建端点并收发、且 B 的 `OK()` 不受影响（验证实例标志未污染进程标志）；预算内回复；预算耗尽可观察；关停期拒绝新端点；重复关停与回调内关停；迟退句柄状态码；注册项与实例独占端口最终释放。
  - 既有用例全绿：`concurrency_contract_test`、`registry_contract_test`、`backend_contract_{memory,nng}`、七项跨进程用例、`shutdown_test`、改写后的 `signal_shutdown_test`。

## 备选方案

| 方案 | 未采纳原因 |
| --- | --- |
| 一个进程只跑一个域，多域靠多进程 | 并行测试与多租户恰恰要在同一进程内隔离；进程边界不能当实例边界用，且进程间无法共享句柄与回调 |
| 保留 Registry 单例，在记录与请求里加域字段做逻辑分区 | 表与端口仍共享：一个域的选举、重同步、断连回收会与另一个域互相影响；隔离退化成「查询时过滤」，复杂度没省掉 |
| 命名域不做端口派生，一律要求显式地址 | 消除碰撞，但「同一个域名在两台机器上写出同样配置」要靠手抄，抄错就是两个域静默共用端口；派生 + 域标识校验把这个错误变成显式失败 |
| 独立 `HELLO` 握手后再发命令 | 每条请求多一个往返；REP 请求本身已带声明，随包校验即可达到「不静默混域」的目的 |
| 用线程局部变量表达当前域 | 端点线程数远多于实例数，跨线程创建端点时域会丢；域必须跟着所有权走，不跟着线程走 |
| 关停时中断仍在运行的 handler 线程 | 用户 handler 无法安全中断；强杀会破坏它正在写的状态，风险高于「状态块延后回收」 |
| 所有 `Shutdown()` 路径都级联 | 程序内调用常被用来「先关 A、再关 B、最后清理」，级联会夺走顺序控制权 |

## 修订记录

| 日期 | 变更 | 原因 |
| --- | --- | --- |
| 2026-12-08 | 初稿，同日采纳（Accepted） | 通信域与独立关停共用一套实例装配，需先定所有权与关停语义 |
