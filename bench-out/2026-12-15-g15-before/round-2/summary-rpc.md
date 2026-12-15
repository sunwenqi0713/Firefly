# RPC 基线

commit `45299a3` · Windows 10.0.26300 · AMD Ryzen 7 8845HS w/ Radeon 780M Graphics · Release · 16 核 · nng

延迟只统计成功调用；`elapsed_s` 覆盖整个窗口，restart 场景含停顿。

| scenario | calls | ok | timeout | error | success_rate | qps | p50_us | p95_us | p99_us | threads |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| rpc_clients1_size64 | 200 | 200 | 0 | 0 | 1 | 18.794 | 55275.700 | 63200.400 | 64648.300 | 43 |
| rpc_clients1_size1024 | 200 | 200 | 0 | 0 | 1 | 24.206 | 44905.300 | 60709.200 | 62835.200 | 43 |
| rpc_clients4_size64 | 800 | 800 | 0 | 0 | 1 | 103.602 | 41801.100 | 58650.900 | 62227 | 49 |
| rpc_clients4_size1024 | 800 | 800 | 0 | 0 | 1 | 105.554 | 33971.600 | 57281.900 | 62864.100 | 49 |
| rpc_restart_clients1_size64 | 200 | 200 | 0 | 0 | 1 | 20.734 | 50082.400 | 63309.100 | 66647.800 | 43 |
