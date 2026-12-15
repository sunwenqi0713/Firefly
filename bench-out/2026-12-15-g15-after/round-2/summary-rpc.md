# RPC 基线

commit `45299a3` · Windows 10.0.26300 · AMD Ryzen 7 8845HS w/ Radeon 780M Graphics · Release · 16 核 · nng

延迟只统计成功调用；`elapsed_s` 覆盖整个窗口，restart 场景含停顿。

| scenario | calls | ok | timeout | error | success_rate | qps | p50_us | p95_us | p99_us | threads |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| rpc_clients1_size64 | 200 | 200 | 0 | 0 | 1 | 19844.600 | 48 | 56.920 | 76.529 | 43 |
| rpc_clients1_size1024 | 200 | 200 | 0 | 0 | 1 | 18023.900 | 52.350 | 60.475 | 79.012 | 43 |
| rpc_clients4_size64 | 800 | 800 | 0 | 0 | 1 | 46392.700 | 78.700 | 125.265 | 166.026 | 49 |
| rpc_clients4_size1024 | 800 | 800 | 0 | 0 | 1 | 41554.600 | 85.700 | 139.515 | 238.418 | 49 |
| rpc_restart_clients1_size64 | 200 | 200 | 0 | 0 | 1 | 556.111 | 52.700 | 105.925 | 150.796 | 43 |
