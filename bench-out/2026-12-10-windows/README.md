# 基线采集记录

- tag: `windows-release`
- 轮数: 3
- 构建: Release
- commit: `816ad68`
- 平台: Windows 10.0.26300 / x64 / 16 核
- 编译器: MSVC 194435209
- 后端: nng · NNG 1.11.0 · Protobuf 6.33.4

复跑命令：

```bash
python scripts/bench_baseline.py --pubsub build-release/firefly_bench_pubsub \
    --rpc build-release/firefly_bench_rpc \
    --scaling build-release/firefly_bench_scaling \
    --out bench-out/windows-release --rounds 3
```

**不要跨机器对比**：绝对数字随 CPU、内核调度与构建类型变化，只有同一台机器上同一份矩阵的轮间波动才有解释力。
