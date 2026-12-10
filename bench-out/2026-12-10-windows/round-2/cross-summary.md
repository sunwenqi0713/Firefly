# 跨进程基线

commit `816ad68` · Windows 10.0.26300 · Release

| scenario | commit | os | build_type | size | rate | subscribers | slow | sent | received | lost | drop_rate | throughput | clients | calls | ok | timeout | error | qps | p99_us |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| cross_pubsub_size64_rate1000_subs1_slow0 | 816ad68 | Windows 10.0.26300 | Release | 64 | 1000 | 1 | 0 | 4988 | 4988 | 0 | 0.000 | 997.331 |  |  |  |  |  |  |  |
| cross_pubsub_size1024_ratemax_subs1_slow0 | 816ad68 | Windows 10.0.26300 | Release | 1024 | 0 | 1 | 0 | 48894 | 23889 | 24950 | 0.511 | 4777.724 |  |  |  |  |  |  |  |
| cross_pubsub_size1024_ratemax_subs4_slow0 | 816ad68 | Windows 10.0.26300 | Release | 1024 | 0 | 4 | 0 | 37128 | 96295 | 52217 | 0.352 | 19258.692 |  |  |  |  |  |  |  |
| cross_pubsub_size1024_ratemax_subs4_slow2 | 816ad68 | Windows 10.0.26300 | Release | 1024 | 0 | 4 | 2 | 45602 | 51372 | 131086 | 0.718 | 10274.256 |  |  |  |  |  |  |  |
| cross_rpc_clients1_size64 | 816ad68 | Windows 10.0.26300 | Release |  |  |  |  |  |  |  |  |  | 1 | 500 | 500 | 0 | 0 | 23.675 | 64224.800 |
| cross_rpc_clients4_size64 | 816ad68 | Windows 10.0.26300 | Release |  |  |  |  |  |  |  |  |  | 4 | 2000 | 2000 | 0 | 0 | 88.262 | 65016.200 |
| cross_rpc_clients4_size1024 | 816ad68 | Windows 10.0.26300 | Release |  |  |  |  |  |  |  |  |  | 4 | 1200 | 1200 | 0 | 0 | 75.440 | 66514.500 |
