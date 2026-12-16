# 性能与资源基线

3.1 的落地说明：工具怎么构建、口径怎么定义、结果怎么留档。行为契约见 [../architecture/contracts.md](../architecture/contracts.md)，测试分组见 [testing.md](testing.md)。

**定位。** 基线用来回答"这次改动有没有让吞吐掉一截""反复启停后资源有没有涨"，不是门禁。CI 只跑结构 smoke（能跑通、样本非空、JSON 字段齐全），**不设性能阈值**——绝对数字随机器与构建类型变化，把它写成 CI 断言只会制造随机红灯。

## 1. 构建

基准工具默认关闭，避免普通消费者与安装包多出无用目标：

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DFIREFLY_BUILD_BENCHMARKS=ON
cmake --build build --target firefly_bench_pubsub
```

- 工具使用独立 proto `benchmarks/bench_messages.proto`，因此**开基准不必同时开测试**。反过来，`BUILD_TESTING=OFF` 时 `ctest` 里没有 `bench_smoke`。
- 官方基线一律用 **Release**。Debug 下吞吐大约只有 Release 的几分之一，混用没有可比性。
- 结果里的 `commit` / `build_type` / `firefly_version` 由 CMake 注入，`os` / `cpu` / `cores` / 依赖版本在运行时读取。不要手写这些字段。

## 2. 工具与参数

### `firefly_bench_pubsub`

同进程发布/订阅，回调订阅。参数：

| 参数 | 说明 |
| --- | --- |
| `--rate N` | 每秒发布条数；`0` 表示不限速（尽可能快） |
| `--size N` | `payload` 字节数 |
| `--duration SEC` | 采样窗口，默认 5 |
| `--warmup SEC` | 预热，默认 1；结束后停 100ms 让在途消息落地，再清零统计 |
| `--subscribers N` | 本进程内的订阅者个数，每个订阅者一个独立 Node |
| `--slow N` | 前 N 个订阅者在回调里 `sleep 500us`，用来制造慢订阅者背压 |
| `--latency` | 采样逐条延迟；**每消息多一次互斥锁**，会压低吞吐 |
| `--channel NAME` | 通道名 |
| `--json PATH` | 写结果 JSON；缺省写 stdout |

四个工具守同一条输出约定：**日志与进度行一律走 stderr，stdout 只放 JSON**（缺省写 stdout），因此可以直接 `| python -c 'import json,sys; ...'`。采集脚本就是按 `json.loads(stdout)` 解析的，任何一行非 JSON 输出都会让整轮矩阵失败——加进度打印时别顺手写 `printf`。

### 跨进程模式

`firefly_bench_pubsub` 与 `firefly_bench_rpc` 支持 `--mode cross`，由两个进程
分工，**不要单独运行**，用 `scripts/bench_cross.py` 驱动：

```bash
python scripts/bench_cross.py build/firefly_bench_pubsub build/firefly_bench_rpc bench-out
```

- Pub/Sub：`--role sub` 先起并打印 `BENCH_SUB_READY`，驱动再起 `--role pub`；
  发布端预热结束后连发若干 `seq==0` 的标记帧，订阅端收到第一条标记即清零
  计数并开始自己的窗口。首发标记可能落在订阅握手之前被丢弃，所以连发、且
  只认第一条。
- RPC：`--role service` 起服务并打印 `BENCH_SERVICE_READY`，客户端
  `--role client` 调用；服务端由驱动在客户端结束后终止（`--serve` 是兜底上限）。
- 合并由驱动完成：发布端只知道发了多少、订阅端只知道收到多少，脚本把两侧
  拼成一条记录，缺一半就判失败而不是猜。
- 跨进程延迟只在**同机**可比（`sent_ns` 来自发布端进程的 `steady_clock`）。

### `firefly_bench_scaling`

订阅者数量曲线：一次运行内依次建 N 个订阅者（每个一个独立 Node），逐点采样，
每点测完即拆，避免上一个点的队列残留污染下一个。

| 参数 | 说明 |
| --- | --- |
| `--counts LIST` | 订阅者数量序列，默认 `1,2,4,8` |
| `--slow-ratio R` | 前 `round(N*R)` 个订阅者在回调里 `sleep 500us` |
| `--size N` | 负载字节数，默认 1024 |
| `--rate N` | 发布速率，`0` 不限速 |
| `--duration SEC` | 每个点的采样窗口，默认 3 |
| `--warmup SEC` | 每个点的预热，默认 0.5 |
| `--json PATH` | 写结果 JSON（`points` 数组） |

与 `bench_pubsub` 的分工：那个一次只跑一个场景、扫描交给脚本；这里一次跑完
一条曲线，因为「订阅者数量」的价值在于同一时刻的相对关系，分批调用会让每点
的机器状态不同，曲线反而不可比。

### `firefly_bench_rpc`

同进程 RPC：一个 `Service` 回显 seq 与 payload，若干 `Client` 并发调用。

| 参数 | 说明 |
| --- | --- |
| `--clients N` | 并发客户端数；**每个 Client 一个独立 Node**（同一 Node 同名 Client 会被查重拒绝） |
| `--calls N` | 每个 Client 的调用次数 |
| `--size N` | 请求与响应的 `payload` 字节数 |
| `--timeout-ms N` | 单次调用预算，默认 2000 |
| `--restart` | 跑到一半删除并重建 `Service`，观察客户端能否自动恢复 |
| `--service NAME` | 服务名 |
| `--json PATH` | 写结果 JSON |

服务端 handler 原样回显：空响应会低估序列化与拷贝成本，测出来的是"空转 RPC"。

### `firefly_bench_soak`

启动/停止 soak：反复建拆端点与实例，看 CPU、RSS、线程数、句柄随轮次的趋势。
前三者测"跑起来多快"，这个测"反复启停之后有没有涨"。

| 参数 | 说明 |
| --- | --- |
| `--phase both\|endpoints\|instances` | 跑哪段循环：一个实例内反复建拆端点 / 每轮新建实例再关停 |
| `--rounds N` | 每段轮数，默认 20（留档用 200） |
| `--endpoints N` | 每轮建几个通道，每个通道一对读者/写者，默认 2 |
| `--messages N` | 每通道每轮发送条数，默认 10 |
| `--size N` | 负载字节数，默认 256 |
| `--drain-ms N` | 实例关停的排空预算，默认 1000 |
| `--json PATH` | 写结果 JSON（`rounds` 数组 + 两段 `summary`） |

每轮先完整建出订阅者、发布者、服务、客户端，跑一轮流量证明它真能用，再全部
拆掉；资源快照只在**拆完之后**取，所以趋势里不含峰值内存。另有一个实例
（另一个域）全程存活，两段循环都在它旁边跑，顺带验证实例级关停互不影响。

口径：

- `summary.<phase>.<指标>` 给 `first` / `last` / `min` / `max` 与
  `slope_per_round`（最小二乘，跳过前 1/5 轮以避开冷启动台阶）。只看斜率会
  漏掉"先涨后回"，四个数一起看；
- `cpu_ms` 是**每轮增量**，不是累计 CPU 时间——累计值求斜率没有意义；
- 送达少于发送（`received < sent`）说明那一轮端点没跑起来：工具以非零退出码
  失败，不把功能退化写进趋势里当噪声；
- 一轮的 `create_ms` 含节点与全部端点；`instances` 段还含 `Runtime::Create`
  与关停，所以它明显大于 `endpoints` 段。

读法：**线程数与句柄数**是泄漏的主判据（进程级计数，不受分配器影响）；RSS
会把分配器的驻留算进来，短程线性增长常见于堆未归还，判断泄漏要看它是否
持续线性、以及线程/句柄是否同步增长。

### `firefly_bench_timeout`

超时/截止路径的唤醒精度：测 `kTimeout` 相对预算截止时刻的延后，不测成功
路径。两条路径：

- `queue`：前一条请求占住 Client 的唯一 I/O 执行者，后一条请求的预算到期由
  独立的排队到期线程兑现（`ClientCore::ExpiryLoop`）；
- `wait`：单条请求在 I/O 执行者中等待响应直到预算耗尽（NNG 走 `RECVTIMEO`，
  内存后端走 `wait_until`）。

| 参数 | 说明 |
| --- | --- |
| `--path both\|queue\|wait` | 测哪条路径（默认 `both`） |
| `--budgets LIST` | 逗号分隔的预算毫秒列表（默认 `1,5,10,15,25,50,100`） |
| `--rounds N` | 每个预算的样本数，默认 100 |
| `--warmup N` | 预热调用次数，默认 3 |
| `--service NAME` / `--domain NAME` | 服务名 / 命名域（默认带 pid 后缀） |
| `--high-res` | 仅 Windows：进程内调用 `timeBeginPeriod(1)` 做对照，**不是库默认行为** |
| `--json PATH` | 写结果 JSON |

口径：`late_ms = 返回时刻 - t0 - budget`，`t0` 取在调用 API 之前（早于内部
deadline），因此是偏大的保守值；`early` 统计 `late_ms < 0` 的样本，契约要求
恒为 0。`wait` 路径在超时后按契约标记连接失配并在下一次调用重建连接，NNG 的
`late_ms` 因而包含重建 socket 的开销，不全是定时器粒度；`handler_started`
给出超时返回前 handler 已进入的样本数。服务端 handler 由门闸阻塞以制造
「服务端不回包」的时序；超时返回必须全部是 `kTimeout`，出现其它错误码时
工具以非零退出并打印原因。

## 3. 口径

发布与订阅两侧分开统计，不把"本地接受"当成"对端收到"：

| 字段 | 含义 |
| --- | --- |
| `result.sent` | 采样窗口内 `Write` 调用次数 |
| `result.accepted` | 其中返回 `kAccepted` 的次数（只代表交给本地传输层） |
| `subscribers[i].received` | 该订阅者回调实际收到的条数 |
| `subscribers[i].expected` | `last_seq - first_seq + 1`，即该订阅者观察到的序号区间长度 |
| `subscribers[i].lost` | `expected - received`，含传输丢弃与接收侧队列丢弃 |
| `result.effective_throughput` | `sum(received) / window_s`，有效吞吐（不是发布速率） |
| `result.effective_drop_rate` | `lost_total / expected_total` |

两点必须注意：

- **`accepted` 等于 `sent` 不代表送达。** 实测中不限速时 `Write` 全部返回 `kAccepted`，而订阅者只收到一成左右——丢弃发生在接收/投递侧，这与 [known-gaps.md](../architecture/known-gaps.md) G8（没有背压）一致。报告要同时给出 `sent` 与 `received`，只报其中一个会误导。
- **延迟只在同机可比。** `BenchMessage.sent_ns` 是发送侧 `steady_clock`，跨机时钟不可比，因此跨进程/跨机场景不得把延迟纳入结论。打开 `--latency` 时报告里会写明额外锁开销。

资源快照在采样窗口前后各取一次（`resources.before` / `resources.after`）：进程累计 CPU 时间、RSS、线程数、句柄数（POSIX 为打开的 fd 数）。这两个快照只描述**单次运行**的增量；反复启停的趋势用 `firefly_bench_soak`，它每轮拆完端点后各取一次，逐轮比较。

RPC 的口径：

| 字段 | 含义 |
| --- | --- |
| `result.calls` | 尝试次数，恒等于 `ok + timeout + error` |
| `result.ok` | 收到响应且状态为 `kOk` |
| `result.timeout` | 本地预算内没等到响应（`kTimeout`） |
| `result.error` | 其它错误码，含服务未找到、传输失败 |
| `result.success_rate` | `ok / calls` |
| `result.qps` | `ok / elapsed_s` |
| `result.latency_us.{p50,p95,p99,max}` | **只统计成功调用**的往返耗时 |

`elapsed_s` 覆盖整个窗口（`--restart` 时含重建服务的停顿），不是各轮成功耗时之和。每次 `SendRequest` 都会重新查发现记录，端点未变时复用已建连接——所以稳态延迟的构成是序列化 + 本机回环传输 + 服务端处理，不含建连成本；口径上的其余注意点见下面的「延迟数字怎么读」。

**延迟数字怎么读。** NNG 适配器的 requester / responder 四条收发路径现在都是**阻塞调用 + 完成即唤醒**：每次阻塞前把剩余预算作为 `SENDTIMEO` / `RECVTIMEO` 下发给 socket，数据到达或关停直接唤醒调用，不再有 20 ms 切片轮询，也不再为 requester 另起线程（它直接跑在 Client 的单 I/O 执行者上）。同一台机器（Windows 16 核）、同矩阵、Release 三轮对照（2026-12-15；原始结果不入库，规则见 §4）：

| 场景 | p50 中位数（前 → 后） | p99 中位数（前 → 后） | qps 中位数（前 → 后） |
| --- | --- | --- | --- |
| clients=1, size=64 | 55.3 ms → 50 µs | 64.6 ms → 139 µs | 18.8 → 16963 |
| clients=1, size=1024 | 44.9 ms → 52 µs | 62.8 ms → 85 µs | 24.2 → 18024 |
| clients=4, size=64 | 41.8 ms → 79 µs | 63.1 ms → 184 µs | 104 → 44718 |
| clients=4, size=1024 | 40.7 ms → 77 µs | 63.4 ms → 238 µs | 106 → 43660 |
| restart, clients=1, size=64 | 53.4 ms → 53 µs | 65.1 ms → 184 µs | 18.6 → 554 |

读法（数字仍然只能在同一台机器上前后比较，但不再需要为机制折扣）：

- 改造前的 30–53 ms / 19–36 qps 是**切片等待**的代价（一次同步调用至少排两个切片，Windows 上 `cv.wait_for` 实际粒度 13–28 ms），不是业务耗时；表中「前」列只作历史对照。
- 改造后的 p50 落在 50–80 µs，量级是序列化 + 回环 + 服务端处理。4 客户端比 1 客户端略高，是因为 Service handler 仍是**单线程串行**：并发请求在服务端排队，不是新增的 I/O 线程瓶颈（本轮前后线程数不变：单客户端 43、4 客户端 49）。`restart` 场景的 qps 只反映重建服务停顿在 `elapsed_s` 里的占比，其 p50 与稳态接近。
- **超时/截止路径**仍走 NNG 自己的定时器，受系统计时粒度影响（Windows 上 `RECVTIMEO=5 ms` 实测 6–26 ms、p50 约 15.6 ms）；成功路径由数据到达直接唤醒、不经过定时器。因此 p99 尾部里的超时样本、以及关停唤醒时延（`nng_close` 撤销已连接 pipe 约 16–22 ms）不要当作稳态耗时。
- 前后两套二进制都在 2026-12-15 同机重建；原始结果里的 `env.commit` 来自构建配置期，不用于区分前后，对照以本节的机器、日期与参数矩阵为准。机制与守卫见 [contracts.md](../architecture/contracts.md) §7、`backend_contract_test::requester_close_wakes_exchange` 与 `backend_contract_test::roundtrip_not_poll_bound`（后者是 G15 的最小复现：旧轮询实现下必红）。

### 超时/截止路径的唤醒精度

`firefly_bench_timeout --path both` 的实测（2026-12-16，Windows 10.0.26300，
16 核，Release，每预算 100 样本，原始 JSON 不入库；复跑参数见 §2）。所有样本
`early = 0`，即 `kTimeout` 不早于截止时间兑现：

| 构建 / 路径 | 预算 1–100 ms 的 p50 | p99 | 最大 | 说明 |
| --- | --- | --- | --- | --- |
| NNG / queue | 1.1–9.0 ms | 10.7–14.9 ms | 23.8 ms | 纯库内排队到期线程 + Windows 等待粒度 |
| NNG / wait | 20.5–31.5 ms | 30.6–40.9 ms | 48.6 ms | 含 NNG `RECVTIMEO` 与超时后重建 req socket |
| 内存 / queue | 0.3–9.1 ms | 10.5–18.0 ms | 22.9 ms | 与 NNG 构建共用同一 `queue` 实现 |
| 内存 / wait | 0.2–9.2 ms | 10.2–15.1 ms | 16.7 ms | 内存后端 `wait_until` |

- 延后不随预算同比例缩小：`queue` 与内存 `wait` 的尾部约 11–23 ms，与 Windows
  约 15.6 ms 的计时粒度同量级；NNG `wait` 的尾部约 31–49 ms，除 NNG 自身定时器
  外还含每次超时后重建 socket 的代价（`nng_close` 约 16–22 ms，见上文）。
- `--high-res`（进程内 `timeBeginPeriod(1)`）在同一台机器上对 NNG `wait` 无可测
  改善（p50 20.7–30.4 ms、最大 46.6 ms），对 `queue` 与内存 `wait` 的部分小预算
  样本有改善但全预算不单调；库默认不调用它，宿主可按需自行设置。
- 因此语义仍是下界保证（[known-gaps.md](../architecture/known-gaps.md) G16、
  [ADR-0012](../decisions/0012-timeout-wakeup-lower-bound-and-timer-granularity.md)）：
  调用方不应依赖毫秒级精确截止，严格上限应留余量或主动取消。测量过程中还暴露
  并修复了一处 `req0` 超时重试缺陷：NNG 提前醒来、剩余不足 1 ms 时原实现会再次
  调用 `nng_recv` 并得到 `NNG_ESTATE`，把本应 `kTimeout` 的调用误报成
  `kTransport`；现在超时即标记失配结束交换，并在 deadline 前补足等待。

## 4. 参数矩阵与留档

`scripts/bench_matrix.py`、`bench_rpc_matrix.py`、`bench_scaling_matrix.py` 与
`bench_cross.py` 跑固定矩阵并把结果落盘。正式基线用 `bench_baseline.py` 串起来：

```bash
python scripts/bench_baseline.py \
    --pubsub build-release/firefly_bench_pubsub \
    --rpc build-release/firefly_bench_rpc \
    --scaling build-release/firefly_bench_scaling \
    --soak build-release/firefly_bench_soak \
    --out bench-out/<tag> --rounds 3 --with-cross scripts/bench_cross.py
```

- 每轮一个子目录，保留原始 JSON；`baseline.csv` 是每轮每场景一行，
  `baseline.md` 给中位数与轮间波动（min–max），`README.md` 记环境与复跑命令。
- 所有脚本都支持 `--quick`：窗口/调用数压缩，只用于冒烟，不能当基线。
- `--reuse` 跳过测量、只按已有 `round-N/` 重算汇总：改的是**汇总口径**（列、单位、
  中位数算法）时用它，别为了换个表格再测一遍——机器状态已经变了，重测等于换了一批数据。

产物：

```
bench-out/raw/pubsub_size64_rate1000.json   每次运行的原始结果（含环境元数据）
bench-out/raw/rpc_clients4_size64.json
bench-out/summary.csv / summary.md          Pub/Sub：吞吐与丢失
bench-out/summary-rpc.csv / summary-rpc.md  RPC：成功率、QPS 与延迟分位
```

矩阵：

- Pub/Sub：`size ∈ {64, 1024, 65536}` × `rate ∈ {1000, 10000, max}`，单订阅者，窗口 5 秒；
  外加多订阅者/慢订阅者对照：`(2,0)`、`(4,0)`、`(4,2)`（size 1024、不限速）；
- RPC：`clients ∈ {1, 4}` × `size ∈ {64, 1024}`，外加一组 `--restart`。重启场景单独成行：
  成功率的含义与稳态不同，不放到同一条曲线里比较；
- 扩展性：`counts = 1,2,4,8` × `slow_ratio ∈ {0, 0.5}`；
- 跨进程：Pub/Sub 四组（含慢订阅者）+ RPC 三组；
- 启停 soak：每轮末尾跑一次 `--rounds 100 --endpoints 4`，`baseline.md` 里给出
  「段 / 指标 × 轮次」的斜率对照表。soak 的"重复"维度是轮次而不是三轮重测，
  所以它不进 `baseline.csv`（那里每行是一个吞吐场景）。

留档要求：**同一台机器、Release、至少三轮**。`bench_baseline.py` 把三轮、四类
矩阵与启停 soak 一次跑完；commit 号在每份 JSON 里。跨机器对比没有意义：绝对数字
随 CPU、内核调度与构建类型变化。

**留档策略：结论进文档，原始数据不入库。** `bench-out/` 是本地/CI 的临时输出目录
（已 `.gitignore`）；CI 运行把整份结果作为 Workflow artifact 保存，本地运行由采集者
决定保留或丢弃。仓库只留可长期复用的知识——机制、口径、量级、边界，以及机器、构建
类型与日期限定；需要复核某次数字时，从 git 历史中的移除前版本或外部归档取原始 JSON。
这样新采集的数百个文件不会污染提交，文档也不必承担逐轮流水。

单独跑 soak（不跑矩阵）时，一条 200 轮的长跑本身就够，同一台机器上跑两次看
`slope_per_round` 是否可重复即可：

```bash
RUN="build-release/firefly_bench_soak --rounds 200 --endpoints 4"
$RUN --json bench-out/soak/endpoints-1.json 2>/dev/null
$RUN --json bench-out/soak/endpoints-2.json 2>/dev/null
```

2026-12-14 在 Windows 16 核上的一次 200 轮留档（Release/NNG 与 Debug/内存后端各一段，
原始 JSON 不入库）给出量级参考：两段各 200 轮、每轮 4 通道各 10 条并做一次 RPC，
送达 8000/8000、RPC 成功 200/200，全部无掉帧；Release/NNG 线程数全程 40、句柄数首轮
补平后 195→201 不再变，RSS 斜率 +2.4（endpoints）/ +0.5（instances）KiB/轮；memory
Debug 线程 1、句柄 93 全程不变，RSS 斜率 +2.5 / +3.2 KiB/轮（Debug 绝对值不可与
Release 跨构建比较）。同一次测量还验证了「端点登记按令牌注销」的收益：同配置内存后端
endpoints 段 RSS 斜率从 +11.7 KiB/轮 降到 +2.5 KiB/轮，且随端点数放大（1 通道
4.9、8 通道 19.6 KiB/轮）的现象消失。

**最近一次 Windows Release 基线的量级（2026-12-15，16 核，三轮中位数；原始结果不入库）**，
只作同机对比参照：

- 同进程 Pub/Sub：限速 1000 时准确落在约 997 msg/s；不限速单订阅者约 4.6–5.6k msg/s
  （64B / 1024B / 64KB 差别不大）；4 订阅者约 17–20k，8 订阅者约 35k；
  `slow_ratio=0.5`（慢订阅者 `sleep 500µs`）时总有效吞吐约减半（4 订阅者约 9–10k）。
  瓶颈在接收/投递侧丢弃而非发布速率，`accepted == sent` 不代表送达（见 §3）。
- 跨进程 Pub/Sub（2026-12-10 留档）：吞吐与同进程同量级（4 订阅者约 19k/s、慢订阅者
  约减半）；跨进程只在同机比吞吐，不把延迟纳入结论。
- 启停 soak（每轮末尾 `--rounds 100 --endpoints 4`）：线程与句柄斜率三轮均为 0.0，
  RSS 斜率在 +1.9–6.2 KiB/轮 间波动；判泄漏以线程/句柄为主，RSS 只看是否持续线性。

## 5. CI

Windows 与 Linux 系统包两个作业在配置时打开 `-DFIREFLY_BUILD_BENCHMARKS=ON`，`bench_smoke` 作为 CTest 用例随全量测试执行（`RUN_SERIAL`，避免并发干扰样本）。`bench-baseline` 作业（手动触发）跑三轮 Release 并上传整份结果，用于 Linux 侧留档。它只校验：

- 进程退出码为 0，输出是合法 JSON；
- `env` 关键字段非空，`params.rate` 与输入一致；
- `sent`、`accepted`、`received` 均大于 0；
- 每个订阅者的序号不倒退，`resources.after.valid` 为真；
- 扩展性工具：`points` 数量与 `--counts` 一致，每个点的 `sent`、`window_s` 非零；
- soak 工具：`rounds` 数量与 `--rounds` 一致（两段各一半）、每轮
  `resources_valid` 为真且 `threads`、`rss_bytes` 非零、`received >= sent`、
  `summary` 两段都带 `slope_per_round`；
- 超时工具：`results` 行数与预算 × 路径数一致，每行 `samples`/`timeout` 等于
  `--rounds`、`other == 0`、`early == 0`，分位单调。

## 6. 当前边界

已交付：同进程 Pub/Sub 与 RPC、跨进程 Pub/Sub 与 RPC、订阅者数量/慢订阅者
曲线、端点与实例反复启停的资源趋势、超时路径唤醒精度、三轮基线汇总。

仍然不做或不做承诺的部分：

- **跨机对比**：`sent_ns` 只在同机可比，跨机只能比吞吐，不能比延迟；
- **RSS 的泄漏判定**：soak 的 `rss_bytes` 含分配器驻留，短程线性增长不等于
  泄漏；以线程数与句柄数为主判据，RSS 看是否持续线性。趋势本身也没有阈值门禁，
  超出预期幅度时人工复核；
- **阈值门禁**：CI 只跑结构 smoke，不设吞吐/延迟/资源阈值——绝对数字随机器变化，
  写死阈值只会制造随机红灯；
- **启用与关闭基准的构建路径对比**：两条路径各自都有 CI 覆盖（开基准的作业
  与默认构建），但没有专门的对照报告。
