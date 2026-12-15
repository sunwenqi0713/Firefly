# g15-before 基线（3 轮）

commit `45299a3` · Windows 10.0.26300 · AMD Ryzen 7 8845HS w/ Radeon 780M Graphics · Release · 16 核 · nng

| 场景 | 轮数 | 中位数 | 最小 | 最大 | 波动 |
| --- | --- | --- | --- | --- | --- |
| pubsub_size1024_rate1000 | 3 | 998.1 | 997.0 | 998.3 | 0.1% |
| pubsub_size1024_rate10000 | 3 | 5182.2 | 4954.7 | 5715.7 | 14.7% |
| pubsub_size1024_ratemax | 3 | 5562.8 | 5044.4 | 5756.8 | 12.8% |
| pubsub_size1024_ratemax_subs2_slow0 | 3 | 9240.0 | 9081.4 | 9914.0 | 9.0% |
| pubsub_size1024_ratemax_subs4_slow0 | 3 | 17739.0 | 17539.5 | 19061.4 | 8.6% |
| pubsub_size1024_ratemax_subs4_slow2 | 3 | 8868.7 | 8818.7 | 9820.1 | 11.3% |
| pubsub_size64_rate1000 | 3 | 998.0 | 997.2 | 998.0 | 0.1% |
| pubsub_size64_rate10000 | 3 | 5088.7 | 4848.2 | 5566.8 | 14.1% |
| pubsub_size64_ratemax | 3 | 5316.2 | 5142.2 | 5351.4 | 3.9% |
| pubsub_size65536_rate1000 | 3 | 997.2 | 997.1 | 1000.0 | 0.3% |
| pubsub_size65536_rate10000 | 3 | 4903.0 | 4743.9 | 5147.8 | 8.2% |
| pubsub_size65536_ratemax | 3 | 5393.4 | 5324.9 | 5731.4 | 7.5% |
| rpc_clients1_size1024 | 3 | 24.2 | 17.0 | 34.1 | 70.8% |
| rpc_clients1_size64 | 3 | 18.8 | 17.0 | 28.4 | 60.4% |
| rpc_clients4_size1024 | 3 | 105.6 | 92.2 | 106.1 | 13.2% |
| rpc_clients4_size64 | 3 | 103.6 | 86.3 | 138.5 | 50.4% |
| rpc_restart_clients1_size64 | 3 | 18.6 | 16.8 | 20.7 | 21.1% |
| slow0.0_subs1 | 3 | 5215.0 | 4930.6 | 5381.0 | 8.6% |
| slow0.0_subs2 | 3 | 9449.3 | 9411.2 | 9981.7 | 6.0% |
| slow0.0_subs4 | 3 | 18693.9 | 18690.2 | 20125.3 | 7.7% |
| slow0.0_subs8 | 3 | 36387.9 | 36037.1 | 37983.5 | 5.3% |
| slow0.5_subs1 | 3 | 4905.3 | 4673.7 | 5261.7 | 12.0% |
| slow0.5_subs2 | 3 | 4691.6 | 4594.6 | 5140.6 | 11.6% |
| slow0.5_subs4 | 3 | 9198.9 | 8828.5 | 10283.3 | 15.8% |
| slow0.5_subs8 | 3 | 18377.4 | 17672.7 | 20051.7 | 12.9% |

吞吐/qps 口径：Pub/Sub 为所有订阅者实际收到之和除以窗口；RPC 为成功调用除以窗口。延迟分位见各轮的 raw JSON。

| 场景 | p99 中位数 | 轮间波动 |
| --- | --- | --- |
| rpc_clients1_size1024 | 62.84 ms | 7.5% |
| rpc_clients1_size64 | 64.65 ms | 10.0% |
| rpc_clients4_size1024 | 63.44 ms | 2.5% |
| rpc_clients4_size64 | 63.09 ms | 2.4% |
| rpc_restart_clients1_size64 | 65.14 ms | 2.3% |

## 启停 soak（每轮内部 100 轮循环，斜率为每轮增量）

| 段 / 指标 | 第1轮 | 第2轮 | 第3轮 |
| --- | --- | --- | --- |
| endpoints / RSS KiB/轮 | 4.5 | 6.4 | 3.4 |
| endpoints / 线程/轮 | 0.0 | 0.0 | 0.0 |
| endpoints / 句柄/轮 | 0.0 | 0.0 | 0.0 |
| instances / RSS KiB/轮 | 0.9 | 0.5 | 1.3 |
| instances / 线程/轮 | 0.0 | 0.0 | 0.0 |
| instances / 句柄/轮 | 0.0 | 0.0 | 0.0 |

线程数与句柄数的斜率应为 0；RSS 斜率的小幅正值来自堆未立即归还，持续线性增长才需要复核（口径见 docs/guides/benchmarks.md §5）。
