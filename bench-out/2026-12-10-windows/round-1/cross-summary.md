# 跨进程基线

commit `816ad68` · Windows 10.0.26300 · Release

| scenario | commit | os | build_type | size | rate | subscribers | slow | sent | received | lost | drop_rate | throughput | clients | calls | ok | timeout | error | qps | p99_us |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| cross_pubsub_size64_rate1000_subs1_slow0 | 816ad68 | Windows 10.0.26300 | Release | 64 | 1000 | 1 | 0 | 5000 | 5000 | 0 | 0.000 | 998.283 |  |  |  |  |  |  |  |
| cross_pubsub_size1024_ratemax_subs1_slow0 | 816ad68 | Windows 10.0.26300 | Release | 1024 | 0 | 1 | 0 | 76404 | 24088 | 51852 | 0.683 | 4817.542 |  |  |  |  |  |  |  |
| cross_pubsub_size1024_ratemax_subs4_slow0 | 816ad68 | Windows 10.0.26300 | Release | 1024 | 0 | 4 | 0 | 48288 | 98755 | 94081 | 0.488 | 19750.842 |  |  |  |  |  |  |  |
| cross_pubsub_size1024_ratemax_subs4_slow2 | 816ad68 | Windows 10.0.26300 | Release | 1024 | 0 | 4 | 2 | 46744 | 51042 | 136168 | 0.727 | 10208.237 |  |  |  |  |  |  |  |
| cross_rpc_clients1_size64 | 816ad68 | Windows 10.0.26300 | Release |  |  |  |  |  |  |  |  |  | 1 | 500 | 500 | 0 | 0 | 31.402 | 57320.500 |
| cross_rpc_clients4_size64 | 816ad68 | Windows 10.0.26300 | Release |  |  |  |  |  |  |  |  |  | 4 | 2000 | 2000 | 0 | 0 | 119.525 | 60701.800 |
| cross_rpc_clients4_size1024 | 816ad68 | Windows 10.0.26300 | Release |  |  |  |  |  |  |  |  |  | 4 | 1200 | 1200 | 0 | 0 | 121.473 | 61351.600 |
