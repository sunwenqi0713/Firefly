#!/usr/bin/env python3
"""正式基线采集：同一台机器、Release、固定矩阵跑 N 轮，汇总成一张表。

用法：
  bench_baseline.py --pubsub <exe> --rpc <exe> --scaling <exe> --out DIR
                    [--rounds 3] [--with-cross <bench_cross.py>] [--quick]

产物：
  <out>/round-1..N/            每轮的原始 JSON 与各矩阵 summary
  <out>/baseline.csv           每轮每场景一行
  <out>/baseline.md            按场景汇总的中位数与波动范围（人读）
  <out>/README.md              环境、commit、轮数、复跑命令

为什么保留每一轮而不是只留汇总：机器状态的漂移往往体现在轮与轮之间，
只看中位数会把"某一轮整体偏慢"这种信号抹掉。波动范围（min–max）与
中位数一起看，才知道一个改动是否真的超出噪声。
"""

import argparse
import csv
import json
import pathlib
import statistics
import subprocess
import sys


def run(cmd, what):
    proc = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    if proc.returncode != 0:
        sys.stderr.write(proc.stdout.decode("utf-8", errors="replace"))
        sys.stderr.write(proc.stderr.decode("utf-8", errors="replace"))
        raise SystemExit("{} failed with {}".format(what, proc.returncode))


def read_csv(path):
    if not path.exists():
        return []
    with path.open(encoding="utf-8") as handle:
        return list(csv.DictReader(handle))


def env_of(raw_dir):
    for path in sorted(raw_dir.glob("*.json")):
        try:
            doc = json.loads(path.read_text(encoding="utf-8"))
        except (json.JSONDecodeError, OSError):
            continue
        if "env" in doc:
            return doc["env"]
    return {}


def aggregate(rows, metric):
    by_scenario = {}
    for row in rows:
        try:
            value = float(row[metric])
        except (KeyError, TypeError, ValueError):
            continue
        by_scenario.setdefault(row["scenario"], []).append(value)
    summary = {}
    for scenario, values in by_scenario.items():
        summary[scenario] = {
            "rounds": len(values),
            "median": statistics.median(values),
            "min": min(values),
            "max": max(values),
            "spread": (max(values) - min(values)) / statistics.median(values)
            if statistics.median(values) else 0.0,
        }
    return summary


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--pubsub", required=True)
    parser.add_argument("--rpc", required=True)
    parser.add_argument("--scaling", required=True)
    parser.add_argument("--out", required=True)
    parser.add_argument("--rounds", type=int, default=3)
    parser.add_argument("--with-cross", default="")
    parser.add_argument("--quick", action="store_true")
    parser.add_argument("--tag", default="baseline")
    parser.add_argument("--reuse", action="store_true",
                        help="不重跑矩阵，只按已有 round-N 目录重算汇总")
    args = parser.parse_args()

    here = pathlib.Path(__file__).resolve().parent
    out = pathlib.Path(args.out)
    out.mkdir(parents=True, exist_ok=True)
    quick = ["--quick"] if args.quick else []
    all_rows = []

    for index in range(1, args.rounds + 1):
        round_dir = out / "round-{}".format(index)
        round_dir.mkdir(parents=True, exist_ok=True)
        if args.reuse:
            # 只改汇总口径时不该再花十几分钟重测：机器状态已经变了，
            # 重测反而把「同一批数据换个视角」变成「另一批数据」。
            if not (round_dir / "summary.csv").exists():
                raise SystemExit("--reuse 需要已存在的 {}".format(round_dir))
        else:
            run([sys.executable, str(here / "bench_matrix.py"), args.pubsub,
                 str(round_dir)] + quick, "pubsub matrix round {}".format(index))
            run([sys.executable, str(here / "bench_rpc_matrix.py"), args.rpc,
                 str(round_dir)] + quick, "rpc matrix round {}".format(index))
            run([sys.executable, str(here / "bench_scaling_matrix.py"),
                 args.scaling, str(round_dir)] + quick,
                "scaling matrix round {}".format(index))
            if args.with_cross:
                run([sys.executable, str(here / "bench_cross.py"), args.pubsub,
                     args.rpc, str(round_dir)] + quick,
                    "cross matrix round {}".format(index))

        for name in ("summary.csv", "summary-rpc.csv", "scaling.csv",
                     "cross-summary.csv"):
            for row in read_csv(round_dir / name):
                row["round"] = index
                all_rows.append(row)

    if not all_rows:
        raise SystemExit("no rows collected")

    fields = sorted({key for row in all_rows for key in row})
    with (out / "baseline.csv").open("w", newline="", encoding="utf-8") as handle:
        writer = csv.DictWriter(handle, fieldnames=fields)
        writer.writeheader()
        writer.writerows(all_rows)

    # Pub/Sub 与扩展性用 throughput，RPC 用 qps；两者是同一列"吞吐"，
    # 用 `or` 回退会让其中一类整块消失，所以合并而不是二选一。
    throughput = aggregate(all_rows, "throughput")
    throughput.update(aggregate(all_rows, "qps"))
    latency = aggregate([r for r in all_rows if "p99_us" in r or "p99" in r],
                        "p99_us" if any("p99_us" in r for r in all_rows) else "p99")
    env = env_of(out / "round-1" / "raw")

    lines = [
        "# {} 基线（{} 轮）".format(args.tag, args.rounds),
        "",
        "commit `{}` · {} · {} · {} · {} 核 · {}".format(
            env.get("commit", "?"), env.get("os", "?"), env.get("cpu", "?"),
            env.get("build_type", "?"), env.get("cores", "?"),
            env.get("backend", "?")),
        "",
        "| 场景 | 轮数 | 中位数 | 最小 | 最大 | 波动 |",
        "| --- | --- | --- | --- | --- | --- |",
    ]
    for scenario, stat in sorted(throughput.items()):
        lines.append("| {} | {} | {:.1f} | {:.1f} | {:.1f} | {:.1%} |".format(
            scenario, stat["rounds"], stat["median"], stat["min"],
            stat["max"], stat["spread"]))
    lines.append("")
    lines.append("吞吐/qps 口径：Pub/Sub 为所有订阅者实际收到之和除以窗口；"
                 "RPC 为成功调用除以窗口。延迟分位见各轮的 raw JSON。")
    if latency:
        lines.append("")
        # 统一换成毫秒：RPC 的 p99 在几十毫秒量级，按 µs 打印会让人误读。
        lines.append("| 场景 | p99 中位数 | 轮间波动 |")
        lines.append("| --- | --- | --- |")
        for scenario, stat in sorted(latency.items()):
            lines.append("| {} | {:.2f} ms | {:.1%} |".format(
                scenario, stat["median"] / 1000.0, stat["spread"]))
    (out / "baseline.md").write_text("\n".join(lines) + "\n", encoding="utf-8")

    readme = [
        "# 基线采集记录",
        "",
        "- tag: `{}`".format(args.tag),
        "- 轮数: {}".format(args.rounds),
        "- 构建: {}".format(env.get("build_type", "?")),
        "- commit: `{}`".format(env.get("commit", "?")),
        "- 平台: {} / {} / {} 核".format(env.get("os", "?"),
                                          env.get("arch", "?"),
                                          env.get("cores", "?")),
        "- 编译器: {}".format(env.get("compiler", "?")),
        "- 后端: {} · NNG {} · Protobuf {}".format(
            env.get("backend", "?"), env.get("nng_version", "?"),
            env.get("protobuf_version", "?")),
        "",
        "复跑命令：",
        "",
        "```bash",
        "python scripts/bench_baseline.py --pubsub build-release/firefly_bench_pubsub \\",
        "    --rpc build-release/firefly_bench_rpc \\",
        "    --scaling build-release/firefly_bench_scaling \\",
        "    --out bench-out/{} --rounds {}".format(args.tag, args.rounds),
        "```",
        "",
        "**不要跨机器对比**：绝对数字随 CPU、内核调度与构建类型变化，"
        "只有同一台机器上同一份矩阵的轮间波动才有解释力。",
    ]
    (out / "README.md").write_text("\n".join(readme) + "\n", encoding="utf-8")

    print("baseline written to {} ({} rows)".format(out, len(all_rows)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
