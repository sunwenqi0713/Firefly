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

日志走 stderr，JSON 走 stdout，可以直接 `| python -c 'import json,sys; ...'`。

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

资源快照在采样窗口前后各取一次（`resources.before` / `resources.after`）：进程累计 CPU 时间、RSS、线程数、句柄数（POSIX 为打开的 fd 数）。反复启停场景看的是多次运行之间 `before` 的变化趋势，不是单次 `after - before`。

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

`elapsed_s` 覆盖整个窗口（`--restart` 时含重建服务的停顿），不是各轮成功耗时之和。当前实现里每次 `SendRequest` 都会重新解析地址并建连，因此延迟主要在连接建立而不是序列化——报告里不要把 RPC 延迟解释成编解码成本。

## 4. 参数矩阵与留档

`scripts/bench_matrix.py` 与 `scripts/bench_rpc_matrix.py` 跑固定矩阵并把结果落盘：

```bash
python scripts/bench_matrix.py build/firefly_bench_pubsub build/bench-out
python scripts/bench_rpc_matrix.py build/firefly_bench_rpc build/bench-out
# 两个脚本都支持 --quick：窗口/调用数压缩，只用于冒烟
```

产物：

```
bench-out/raw/pubsub_size64_rate1000.json   每次运行的原始结果（含环境元数据）
bench-out/raw/rpc_clients4_size64.json
bench-out/summary.csv / summary.md          Pub/Sub：吞吐与丢失
bench-out/summary-rpc.csv / summary-rpc.md  RPC：成功率、QPS 与延迟分位
```

两个矩阵：

- Pub/Sub：`size ∈ {64, 1024, 65536}` × `rate ∈ {1000, 10000, max}`，单订阅者，窗口 5 秒；
- RPC：`clients ∈ {1, 4}` × `size ∈ {64, 1024}`，外加一组 `--restart`。重启场景单独成行：成功率的含义与稳态不同，不放到同一条曲线里比较。

留档要求：**同一台机器、Release、至少三轮**，把 `summary*.csv` 与 commit 号一起保存；跨机器对比没有意义。

## 5. CI

Windows 与 Linux 系统包两个作业在配置时打开 `-DFIREFLY_BUILD_BENCHMARKS=ON`，`bench_smoke` 作为 CTest 用例随全量测试执行（`RUN_SERIAL`，避免并发干扰样本）。它只校验：

- 进程退出码为 0，输出是合法 JSON；
- `env` 关键字段非空，`params.rate` 与输入一致；
- `sent`、`accepted`、`received` 均大于 0；
- 每个订阅者的序号不倒退，`resources.after.valid` 为真。

## 6. 当前边界

已交付同进程 Pub/Sub 与 RPC。以下部分仍在推进，**不要用现有工具得出跨进程结论**：

- 跨进程 Pub/Sub 与跨进程 RPC（`--mode cross` 尚未实现）；
- 扩展性场景（多订阅者扫描、慢订阅者比例、订阅者数量对吞吐的影响）；
- 服务反复启停后的资源趋势（单次 `--restart` 只验证恢复，不构成趋势）；
- 启用与关闭基准的构建路径对比验证。

在补齐之前，跨进程性能只能用现有跨进程用例的时延（秒级）做定性判断，不能当吞吐基线。
