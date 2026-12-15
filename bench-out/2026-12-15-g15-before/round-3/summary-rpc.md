# RPC 基线

commit `45299a3` · Windows 10.0.26300 · AMD Ryzen 7 8845HS w/ Radeon 780M Graphics · Release · 16 核 · nng

延迟只统计成功调用；`elapsed_s` 覆盖整个窗口，restart 场景含停顿。

| scenario | calls | ok | timeout | error | success_rate | qps | p50_us | p95_us | p99_us | threads |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| rpc_clients1_size64 | 200 | 200 | 0 | 0 | 1 | 17.009 | 61516.100 | 63361.300 | 64277.900 | 43 |
| rpc_clients1_size1024 | 200 | 200 | 0 | 0 | 1 | 16.992 | 61251.700 | 63744 | 65159.300 | 43 |
| rpc_clients4_size64 | 800 | 800 | 0 | 0 | 1 | 86.336 | 49932.100 | 59082.700 | 63087.300 | 49 |
| rpc_clients4_size1024 | 800 | 800 | 0 | 0 | 1 | 92.191 | 48941.400 | 60472.900 | 63438.500 | 49 |
| rpc_restart_clients1_size64 | 200 | 200 | 0 | 0 | 1 | 18.556 | 53380.200 | 63789.800 | 65121.700 | 43 |
