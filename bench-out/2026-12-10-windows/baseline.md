# windows-release 基线（3 轮）

commit `816ad68` · Windows 10.0.26300 · AMD Ryzen 7 8845HS w/ Radeon 780M Graphics · Release · 16 核 · nng

| 场景 | 轮数 | 中位数 | 最小 | 最大 | 波动 |
| --- | --- | --- | --- | --- | --- |
| cross_pubsub_size1024_ratemax_subs1_slow0 | 3 | 4777.7 | 4642.8 | 4817.5 | 3.7% |
| cross_pubsub_size1024_ratemax_subs4_slow0 | 3 | 19258.7 | 16763.6 | 19750.8 | 15.5% |
| cross_pubsub_size1024_ratemax_subs4_slow2 | 3 | 10208.2 | 8707.7 | 10274.3 | 15.3% |
| cross_pubsub_size64_rate1000_subs1_slow0 | 3 | 997.4 | 997.3 | 998.3 | 0.1% |
| cross_rpc_clients1_size64 | 3 | 23.9 | 23.7 | 31.4 | 32.3% |
| cross_rpc_clients4_size1024 | 3 | 97.0 | 75.4 | 121.5 | 47.5% |
| cross_rpc_clients4_size64 | 3 | 108.8 | 88.3 | 119.5 | 28.7% |
| pubsub_size1024_rate1000 | 3 | 998.2 | 998.1 | 998.4 | 0.0% |
| pubsub_size1024_rate10000 | 3 | 4916.8 | 4487.3 | 5295.5 | 16.4% |
| pubsub_size1024_ratemax | 3 | 5374.4 | 5174.0 | 5536.0 | 6.7% |
| pubsub_size1024_ratemax_subs2_slow0 | 3 | 9927.6 | 9605.7 | 10193.8 | 5.9% |
| pubsub_size1024_ratemax_subs4_slow0 | 3 | 19608.7 | 19307.4 | 20761.8 | 7.4% |
| pubsub_size1024_ratemax_subs4_slow2 | 3 | 10320.4 | 10141.5 | 10430.8 | 2.8% |
| pubsub_size64_rate1000 | 3 | 998.1 | 997.3 | 998.2 | 0.1% |
| pubsub_size64_rate10000 | 3 | 5140.2 | 4664.8 | 5202.3 | 10.5% |
| pubsub_size64_ratemax | 3 | 5244.0 | 5194.2 | 5320.2 | 2.4% |
| pubsub_size65536_rate1000 | 3 | 998.1 | 997.3 | 998.3 | 0.1% |
| pubsub_size65536_rate10000 | 3 | 4669.7 | 4667.8 | 5295.7 | 13.4% |
| pubsub_size65536_ratemax | 3 | 5584.6 | 5390.4 | 5935.2 | 9.8% |
| rpc_clients1_size1024 | 3 | 31.2 | 21.0 | 35.7 | 47.0% |
| rpc_clients1_size64 | 3 | 33.2 | 21.0 | 34.1 | 39.6% |
| rpc_clients4_size1024 | 3 | 122.1 | 78.7 | 124.9 | 37.9% |
| rpc_clients4_size64 | 3 | 123.7 | 70.2 | 127.7 | 46.5% |
| rpc_restart_clients1_size64 | 3 | 29.4 | 18.8 | 31.0 | 41.5% |
| slow0.0_subs1 | 3 | 5178.7 | 4936.0 | 5506.0 | 11.0% |
| slow0.0_subs2 | 3 | 9900.3 | 9868.8 | 10184.6 | 3.2% |
| slow0.0_subs4 | 3 | 19697.5 | 18520.1 | 19741.9 | 6.2% |
| slow0.0_subs8 | 3 | 40152.8 | 38509.0 | 40782.4 | 5.7% |
| slow0.5_subs1 | 3 | 5362.3 | 5303.0 | 5604.0 | 5.6% |
| slow0.5_subs2 | 3 | 5153.3 | 4351.3 | 5195.0 | 16.4% |
| slow0.5_subs4 | 3 | 9441.9 | 8810.9 | 10514.1 | 18.0% |
| slow0.5_subs8 | 3 | 17671.9 | 16804.5 | 20594.1 | 21.4% |

吞吐/qps 口径：Pub/Sub 为所有订阅者实际收到之和除以窗口；RPC 为成功调用除以窗口。延迟分位见各轮的 raw JSON。

| 场景 | p99 中位数 | 轮间波动 |
| --- | --- | --- |
| cross_rpc_clients1_size64 | 63.37 ms | 10.9% |
| cross_rpc_clients4_size1024 | 62.48 ms | 8.3% |
| cross_rpc_clients4_size64 | 63.21 ms | 6.8% |
| rpc_clients1_size1024 | 59.88 ms | 21.6% |
| rpc_clients1_size64 | 61.46 ms | 14.7% |
| rpc_clients4_size1024 | 64.96 ms | 9.8% |
| rpc_clients4_size64 | 63.83 ms | 6.8% |
| rpc_restart_clients1_size64 | 60.56 ms | 15.3% |
