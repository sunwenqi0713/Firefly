# RPC 基线

commit `816ad68` · Windows 10.0.26300 · AMD Ryzen 7 8845HS w/ Radeon 780M Graphics · Release · 16 核 · nng

延迟只统计成功调用；`elapsed_s` 覆盖整个窗口，restart 场景含停顿。

| scenario | calls | ok | timeout | error | success_rate | qps | p50_us | p95_us | p99_us | threads |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| rpc_clients1_size64 | 200 | 200 | 0 | 0 | 1 | 34.111 | 29355.700 | 50133.500 | 61461.800 | 43 |
| rpc_clients1_size1024 | 200 | 200 | 0 | 0 | 1 | 35.701 | 20631 | 49589.800 | 52145.200 | 43 |
| rpc_clients4_size64 | 800 | 800 | 0 | 0 | 1 | 123.693 | 30005 | 55807 | 63834.400 | 49 |
| rpc_clients4_size1024 | 800 | 800 | 0 | 0 | 1 | 122.062 | 30024.200 | 50749 | 64955.700 | 49 |
| rpc_restart_clients1_size64 | 200 | 200 | 0 | 0 | 1 | 29.377 | 30051 | 50836.200 | 60562.400 | 43 |
