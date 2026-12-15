# 基线采集记录

- tag: `g15-before`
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
    --out bench-out/g15-before --rounds 3
```

**不要跨机器对比**：绝对数字随 CPU、内核调度与构建类型变化，只有同一台机器上同一份矩阵的轮间波动才有解释力。

## G15 对照说明

- 本目录是 **改动前**（NNG requester/responder 仍为「非阻塞 + 20 ms 切片轮询」）的基线；
  同期对照目录为 `bench-out/2026-12-15-g15-after`。两轮使用同一台机器、同一份参数矩阵、
  同一组 Release 构建入口，前后各三轮。
- `env.commit` 是构建配置期写入的提交号（`45299a3`）；两套二进制都在 2026-12-15 于同一
  工作区重建，对照以目录名与 `docs/guides/benchmarks.md`「延迟数字怎么读」为准。
