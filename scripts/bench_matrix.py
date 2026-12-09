#!/usr/bin/env python3
"""3.1 参数扫描 + 汇总：对 bench_pubsub 跑一组固定场景，落原始 JSON 与汇总表。

用法：
  bench_matrix.py <exe> <out-dir> [--quick]

产物：
  <out>/raw/*.json   每次运行的原始结果（含环境元数据，可直接对比）
  <out>/summary.csv  一行一个场景，便于跨提交/跨机器对比
  <out>/summary.md   人读表格

默认矩阵是"正式基线"的短版本：5 秒窗口。--quick 把窗口压到 1 秒，
给 CI 或本地冒烟用。机器、构建类型、commit 都从 JSON 里读，脚本不自己猜。
"""

import csv
import json
import pathlib
import subprocess
import sys

SIZES = (64, 1024, 65536)
RATES = (1000, 10000, 0)  # 0 = 不限速


def run_once(exe, out_dir, size, rate, duration, warmup):
    args = [
        exe,
        "--rate", str(rate),
        "--size", str(size),
        "--duration", str(duration),
        "--warmup", str(warmup),
        "--subscribers", "1",
    ]
    proc = subprocess.run(args, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                          timeout=300)
    if proc.returncode != 0:
        sys.stderr.write(proc.stderr.decode("utf-8", errors="replace"))
        raise SystemExit("bench failed: {} (size={}, rate={})".format(
            proc.returncode, size, rate))
    doc = json.loads(proc.stdout.decode("utf-8", errors="replace"))
    name = "pubsub_size{}_rate{}".format(size, rate if rate else "max")
    path = out_dir / "raw" / (name + ".json")
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(doc, ensure_ascii=False, indent=2), encoding="utf-8")
    return name, doc


def flatten(name, doc):
    sub = doc["subscribers"][0]
    result = doc["result"]
    env = doc["env"]
    return {
        "scenario": name,
        "backend": env["backend"],
        "build_type": env["build_type"],
        "commit": env["commit"],
        "os": env["os"],
        "cpu": env["cpu"],
        "cores": env["cores"],
        "size": doc["params"]["size"],
        "rate": doc["params"]["rate"],
        "duration_s": result["window_s"],
        "sent": result["sent"],
        "accepted": result["accepted"],
        "received": sub["received"],
        "lost": sub["lost"],
        "drop_rate": sub["drop_rate"],
        "publish_rate": result["publish_rate"],
        "throughput": result["effective_throughput"],
        "cpu_s": doc["resources"]["after"]["cpu_s"],
        "rss_bytes": doc["resources"]["after"]["rss_bytes"],
        "threads": doc["resources"]["after"]["threads"],
        "handles": doc["resources"]["after"]["handles"],
    }


def write_csv(path, rows):
    with path.open("w", newline="", encoding="utf-8") as handle:
        writer = csv.DictWriter(handle, fieldnames=list(rows[0].keys()))
        writer.writeheader()
        writer.writerows(rows)


def write_markdown(path, rows):
    columns = ["scenario", "sent", "received", "lost", "drop_rate",
               "publish_rate", "throughput", "cpu_s", "rss_bytes", "threads",
               "handles"]
    lines = ["| " + " | ".join(columns) + " |",
             "| " + " | ".join("---" for _ in columns) + " |"]
    for row in rows:
        cells = []
        for column in columns:
            value = row[column]
            if isinstance(value, float):
                cells.append("{:.3f}".format(value))
            else:
                cells.append(str(value))
        lines.append("| " + " | ".join(cells) + " |")
    first = rows[0]
    header = [
        "# Pub/Sub 基线",
        "",
        "commit `{}` · {} · {} · {} · {} 核 · {}".format(
            first["commit"], first["os"], first["cpu"], first["build_type"],
            first["cores"], first["backend"]),
        "",
    ]
    path.write_text("\n".join(header + lines) + "\n", encoding="utf-8")


def main() -> int:
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    quick = "--quick" in sys.argv
    if len(args) != 2:
        print("usage: bench_matrix.py <exe> <out-dir> [--quick]", file=sys.stderr)
        return 2
    exe, out = args[0], pathlib.Path(args[1])
    duration = 1.0 if quick else 5.0
    warmup = 0.2 if quick else 1.0
    out.mkdir(parents=True, exist_ok=True)

    rows = []
    for size in SIZES:
        for rate in RATES:
            name, doc = run_once(exe, out, size, rate, duration, warmup)
            row = flatten(name, doc)
            rows.append(row)
            print("{:<28} send={:>8} recv={:>8} drop={:.3f} "
                  "throughput={:>10.1f}".format(
                      name, row["sent"], row["received"], row["drop_rate"],
                      row["throughput"]))

    write_csv(out / "summary.csv", rows)
    write_markdown(out / "summary.md", rows)
    print("wrote {} scenarios to {}".format(len(rows), out))
    return 0


if __name__ == "__main__":
    sys.exit(main())
