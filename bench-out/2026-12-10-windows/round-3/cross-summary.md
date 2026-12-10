# 跨进程基线

commit `816ad68` · Windows 10.0.26300 · Release

| scenario | commit | os | build_type | size | rate | subscribers | slow | sent | received | lost | drop_rate | throughput | clients | calls | ok | timeout | error | qps | p99_us |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| cross_pubsub_size64_rate1000_subs1_slow0 | 816ad68 | Windows 10.0.26300 | Release | 64 | 1000 | 1 | 0 | 4997 | 4997 | 0 | 0.000 | 997.405 |  |  |  |  |  |  |  |
| cross_pubsub_size1024_ratemax_subs1_slow0 | 816ad68 | Windows 10.0.26300 | Release | 1024 | 0 | 1 | 0 | 74810 | 23214 | 51596 | 0.690 | 4642.772 |  |  |  |  |  |  |  |
| cross_pubsub_size1024_ratemax_subs4_slow0 | 816ad68 | Windows 10.0.26300 | Release | 1024 | 0 | 4 | 0 | 49169 | 83819 | 112857 | 0.574 | 16763.632 |  |  |  |  |  |  |  |
| cross_pubsub_size1024_ratemax_subs4_slow2 | 816ad68 | Windows 10.0.26300 | Release | 1024 | 0 | 4 | 2 | 49016 | 43539 | 152477 | 0.778 | 8707.713 |  |  |  |  |  |  |  |
| cross_rpc_clients1_size64 | 816ad68 | Windows 10.0.26300 | Release |  |  |  |  |  |  |  |  |  | 1 | 500 | 500 | 0 | 0 | 23.909 | 63373.400 |
| cross_rpc_clients4_size64 | 816ad68 | Windows 10.0.26300 | Release |  |  |  |  |  |  |  |  |  | 4 | 2000 | 2000 | 0 | 0 | 108.783 | 63214.800 |
| cross_rpc_clients4_size1024 | 816ad68 | Windows 10.0.26300 | Release |  |  |  |  |  |  |  |  |  | 4 | 1200 | 1200 | 0 | 0 | 96.971 | 62483.800 |
