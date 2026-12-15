# 基线采集记录

- tag: `g15-after`
- 轮数: 3
- 构建: Release
- commit: `45299a3`
- 平台: Windows 10.0.26300 / x64 / 16 核
- 编译器: MSVC 194435209
- 后端: nng · NNG 1.11.0 · Protobuf 6.33.4

复跑命令：

```bash
python scripts/bench_baseline.py --pubsub build-release/firefly_bench_pubsub \
    --rpc build-release/firefly_bench_rpc \
    --scaling build-release/firefly_bench_scaling \
    --soak build-release/firefly_bench_soak \
    --out bench-out/g15-after --rounds 3
```

**不要跨机器对比**：绝对数字随 CPU、内核调度与构建类型变化，只有同一台机器上同一份矩阵的轮间波动才有解释力。

## G15 对照说明

- 本目录是 **改动后**（requester/responder 阻塞收发，剩余预算经 `SENDTIMEO`/`RECVTIMEO`
  下发，不再有 20 ms 轮询切片）的基线；同期对照目录为 `bench-out/2026-12-15-g15-before`。
  前后各三轮，同一台机器、同一份参数矩阵。
- `env.commit` 是构建配置期写入的提交号（`45299a3`）；两套二进制都在 2026-12-15 于同一
  工作区重建，对照以目录名与 `docs/guides/benchmarks.md`「延迟数字怎么读」为准。
