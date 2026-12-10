#!/usr/bin/env python3
"""扩展性矩阵：订阅者数量曲线 + 慢订阅者比例。

用法：
  bench_scaling_matrix.py <exe> <out-dir> [--quick]

产物：
  <out>/scaling-raw/<ratio>/counts<...>.json
  <out>/scaling.csv / scaling.md

同一比例下多个订阅者数量由工具一次跑完（同机同刻，点与点可比）；
不同比例分多次调用，因为慢订阅者会改变进程内的线程负载，混在一次里
后一个点会被前一个点的慢回调拖累。
"""

import csv
import json
import pathlib
import subprocess
import sys

COUNTS = "1,2,4,8"
RATIOS = (0.0, 0.5)


def run_once(exe, out_dir, ratio, duration, warmup):
    args = [exe, "--counts", COUNTS, "--slow-ratio", str(ratio),
            "--size", "1024", "--rate", "0",
            "--duration", str(duration), "--warmup", str(warmup)]
    proc = subprocess.run(args, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                          timeout=600)
    if proc.returncode != 0:
        sys.stderr.write(proc.stderr.decode("utf-8", errors="replace"))
        raise SystemExit("scaling run failed: {} (ratio={})".format(
            proc.returncode, ratio))
    doc = json.loads(proc.stdout.decode("utf-8", errors="replace"))
    name = "slow{:.1f}".format(ratio)
    path = out_dir / "scaling-raw" / (name + ".json")
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(doc, ensure_ascii=False, indent=2), encoding="utf-8")
    return name, doc


def flatten(name, doc):
    env = doc["env"]
    rows = []
    for point in doc["points"]:
        rows.append({
            "scenario": "{}_subs{}".format(name, point["subscribers"]),
            "commit": env["commit"],
            "os": env["os"],
            "cpu": env["cpu"],
            "cores": env["cores"],
            "build_type": env["build_type"],
            "slow_ratio": doc["params"]["slow_ratio"],
            "subscribers": point["subscribers"],
            "slow": point["slow_subscribers"],
            "sent": point["sent"],
            "received": point["received_total"],
            "lost": point["lost_total"],
            "drop_rate": point["effective_drop_rate"],
            "throughput": point["effective_throughput"],
            "window_s": point["window_s"],
        })
    return rows


def main() -> int:
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    quick = "--quick" in sys.argv
    if len(args) != 2:
        print("usage: bench_scaling_matrix.py <exe> <out-dir> [--quick]",
              file=sys.stderr)
        return 2
    exe, out = args[0], pathlib.Path(args[1])
    duration = 1.0 if quick else 3.0
    warmup = 0.2 if quick else 0.5
    out.mkdir(parents=True, exist_ok=True)

    rows = []
    for ratio in RATIOS:
        name, doc = run_once(exe, out, ratio, duration, warmup)
        for row in flatten(name, doc):
            rows.append(row)
            print("{:<22} subs={:<2} throughput={:>10.1f} drop={:.3f}".format(
                row["scenario"], row["subscribers"], row["throughput"],
                row["drop_rate"]))

    with (out / "scaling.csv").open("w", newline="", encoding="utf-8") as handle:
        writer = csv.DictWriter(handle, fieldnames=list(rows[0].keys()))
        writer.writeheader()
        writer.writerows(rows)

    columns = ["scenario", "subscribers", "slow", "sent", "received", "lost",
               "drop_rate", "throughput"]
    lines = ["| " + " | ".join(columns) + " |",
             "| " + " | ".join("---" for _ in columns) + " |"]
    for row in rows:
        cells = ["{:.3f}".format(row[c]) if isinstance(row[c], float) else str(row[c])
                 for c in columns]
        lines.append("| " + " | ".join(cells) + " |")
    first = rows[0]
    header = ["# 扩展性基线", "",
              "commit `{}` · {} · {} · {} 核".format(
                  first["commit"], first["os"], first["cpu"], first["cores"]), ""]
    (out / "scaling.md").write_text("\n".join(header + lines) + "\n",
                                   encoding="utf-8")
    print("wrote {} scaling points to {}".format(len(rows), out))
    return 0


if __name__ == "__main__":
    sys.exit(main())
