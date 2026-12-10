# RPC 基线

commit `816ad68` · Windows 10.0.26300 · AMD Ryzen 7 8845HS w/ Radeon 780M Graphics · Release · 16 核 · nng

延迟只统计成功调用；`elapsed_s` 覆盖整个窗口，restart 场景含停顿。

| scenario | calls | ok | timeout | error | success_rate | qps | p50_us | p95_us | p99_us | threads |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| rpc_clients1_size64 | 200 | 200 | 0 | 0 | 1 | 20.965 | 50061.700 | 62258.200 | 65127.300 | 43 |
| rpc_clients1_size1024 | 200 | 200 | 0 | 0 | 1 | 21.031 | 49963.300 | 60393.900 | 65056.400 | 43 |
| rpc_clients4_size64 | 800 | 800 | 0 | 0 | 1 | 70.167 | 60934.300 | 63864.500 | 64901.100 | 49 |
| rpc_clients4_size1024 | 800 | 800 | 0 | 0 | 1 | 78.705 | 51943.400 | 63672.900 | 67859.700 | 49 |
| rpc_restart_clients1_size64 | 200 | 200 | 0 | 0 | 1 | 18.823 | 51469.300 | 63482.100 | 65656 | 43 |
