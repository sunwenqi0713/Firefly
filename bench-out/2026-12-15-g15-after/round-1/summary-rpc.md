# RPC 基线

commit `45299a3` · Windows 10.0.26300 · AMD Ryzen 7 8845HS w/ Radeon 780M Graphics · Release · 16 核 · nng

延迟只统计成功调用；`elapsed_s` 覆盖整个窗口，restart 场景含停顿。

| scenario | calls | ok | timeout | error | success_rate | qps | p50_us | p95_us | p99_us | threads |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| rpc_clients1_size64 | 200 | 200 | 0 | 0 | 1 | 16963.100 | 50.050 | 107.065 | 139.437 | 43 |
| rpc_clients1_size1024 | 200 | 200 | 0 | 0 | 1 | 15398.200 | 53.150 | 99.560 | 175.099 | 43 |
| rpc_clients4_size64 | 800 | 800 | 0 | 0 | 1 | 44718.200 | 77.900 | 132.510 | 228.220 | 49 |
| rpc_clients4_size1024 | 800 | 800 | 0 | 0 | 1 | 43660.300 | 77.250 | 137.510 | 322.734 | 49 |
| rpc_restart_clients1_size64 | 200 | 200 | 0 | 0 | 1 | 553.590 | 55.050 | 104.385 | 184.439 | 43 |
