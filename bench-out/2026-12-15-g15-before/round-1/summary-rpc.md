# RPC 基线

commit `45299a3` · Windows 10.0.26300 · AMD Ryzen 7 8845HS w/ Radeon 780M Graphics · Release · 16 核 · nng

延迟只统计成功调用；`elapsed_s` 覆盖整个窗口，restart 场景含停顿。

| scenario | calls | ok | timeout | error | success_rate | qps | p50_us | p95_us | p99_us | threads |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| rpc_clients1_size64 | 200 | 200 | 0 | 0 | 1 | 28.364 | 24317.700 | 67215 | 70712.300 | 43 |
| rpc_clients1_size1024 | 200 | 200 | 0 | 0 | 1 | 34.122 | 21090.700 | 50634.700 | 60462.600 | 43 |
| rpc_clients4_size64 | 800 | 800 | 0 | 0 | 1 | 138.529 | 20596.500 | 50086.300 | 63715 | 49 |
| rpc_clients4_size1024 | 800 | 800 | 0 | 0 | 1 | 106.110 | 40706.500 | 59806.900 | 64480.700 | 49 |
| rpc_restart_clients1_size64 | 200 | 200 | 0 | 0 | 1 | 16.816 | 56091 | 63642.900 | 65141.200 | 43 |
