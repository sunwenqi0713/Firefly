# RPC 基线

commit `45299a3` · Windows 10.0.26300 · AMD Ryzen 7 8845HS w/ Radeon 780M Graphics · Release · 16 核 · nng

延迟只统计成功调用；`elapsed_s` 覆盖整个窗口，restart 场景含停顿。

| scenario | calls | ok | timeout | error | success_rate | qps | p50_us | p95_us | p99_us | threads |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| rpc_clients1_size64 | 200 | 200 | 0 | 0 | 1 | 16158.700 | 52.550 | 90.705 | 148.343 | 43 |
| rpc_clients1_size1024 | 200 | 200 | 0 | 0 | 1 | 18944.100 | 50 | 60 | 85.186 | 43 |
| rpc_clients4_size64 | 800 | 800 | 0 | 0 | 1 | 40189.700 | 89.700 | 135.405 | 184.188 | 49 |
| rpc_clients4_size1024 | 800 | 800 | 0 | 0 | 1 | 48990.500 | 75.550 | 105.930 | 150.567 | 49 |
| rpc_restart_clients1_size64 | 200 | 200 | 0 | 0 | 1 | 545.018 | 53.200 | 134.890 | 249.418 | 43 |
