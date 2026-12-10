# RPC 基线

commit `816ad68` · Windows 10.0.26300 · AMD Ryzen 7 8845HS w/ Radeon 780M Graphics · Release · 16 核 · nng

延迟只统计成功调用；`elapsed_s` 覆盖整个窗口，restart 场景含停顿。

| scenario | calls | ok | timeout | error | success_rate | qps | p50_us | p95_us | p99_us | threads |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| rpc_clients1_size64 | 200 | 200 | 0 | 0 | 1 | 33.215 | 29871.700 | 50235.500 | 56094.800 | 43 |
| rpc_clients1_size1024 | 200 | 200 | 0 | 0 | 1 | 31.180 | 30097.700 | 51840 | 59882.900 | 43 |
| rpc_clients4_size64 | 800 | 800 | 0 | 0 | 1 | 127.665 | 29845.500 | 51483.800 | 60549.400 | 49 |
| rpc_clients4_size1024 | 800 | 800 | 0 | 0 | 1 | 124.935 | 29785.900 | 51870.300 | 61479.900 | 49 |
| rpc_restart_clients1_size64 | 200 | 200 | 0 | 0 | 1 | 31.020 | 30085 | 50157.100 | 56385.100 | 43 |
