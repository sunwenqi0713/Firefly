#!/usr/bin/env python3
"""3.1 RPC 参数扫描 + 汇总。

用法：
  bench_rpc_matrix.py <exe> <out-dir> [--quick]

产物与 bench_matrix.py 保持同一形态（raw/*.json + summary-rpc.csv/md），
但列不同：RPC 关注成功率、超时与延迟分位，而不是丢失与吞吐。
"""

import csv
import json
import pathlib
import subprocess
import sys


def run_once(exe, out_dir, name, args):
    proc = subprocess.run([exe] + args, stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE, timeout=600)
    if proc.returncode != 0:
        sys.stderr.write(proc.stderr.decode("utf-8", errors="replace"))
        raise SystemExit("bench_rpc failed: {} {}".format(
            proc.returncode, " ".join(args)))
    doc = json.loads(proc.stdout.decode("utf-8", errors="replace"))
    path = out_dir / "raw" / (name + ".json")
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(doc, ensure_ascii=False, indent=2),
                    encoding="utf-8")
    return doc


def flatten(name, doc):
    result = doc["result"]
    latency = result["latency_us"]
    env = doc["env"]
    return {
        "scenario": name,
        "backend": env["backend"],
        "build_type": env["build_type"],
        "commit": env["commit"],
        "os": env["os"],
        "cpu": env["cpu"],
        "cores": env["cores"],
        "clients": doc["params"]["clients"],
        "calls_per_client": doc["params"]["calls_per_client"],
        "size": doc["params"]["size"],
        "restart": doc["params"]["restart"],
        "calls": result["calls"],
        "ok": result["ok"],
        "timeout": result["timeout"],
        "error": result["error"],
        "success_rate": result["success_rate"],
        "elapsed_s": result["elapsed_s"],
        "qps": result["qps"],
        "p50_us": latency["p50"],
        "p95_us": latency["p95"],
        "p99_us": latency["p99"],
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
    columns = ["scenario", "calls", "ok", "timeout", "error", "success_rate",
               "qps", "p50_us", "p95_us", "p99_us", "threads"]
    lines = ["| " + " | ".join(columns) + " |",
             "| " + " | ".join("---" for _ in columns) + " |"]
    for row in rows:
        cells = []
        for column in columns:
            value = row[column]
            cells.append("{:.3f}".format(value) if isinstance(value, float)
                         else str(value))
        lines.append("| " + " | ".join(cells) + " |")
    first = rows[0]
    header = [
        "# RPC 基线",
        "",
        "commit `{}` · {} · {} · {} · {} 核 · {}".format(
            first["commit"], first["os"], first["cpu"], first["build_type"],
            first["cores"], first["backend"]),
        "",
        "延迟只统计成功调用；`elapsed_s` 覆盖整个窗口，restart 场景含停顿。",
        "",
    ]
    path.write_text("\n".join(header + lines) + "\n", encoding="utf-8")


def main() -> int:
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    quick = "--quick" in sys.argv
    if len(args) != 2:
        print("usage: bench_rpc_matrix.py <exe> <out-dir> [--quick]",
              file=sys.stderr)
        return 2
    exe, out = args[0], pathlib.Path(args[1])
    calls = 100 if quick else 200
    out.mkdir(parents=True, exist_ok=True)

    scenarios = []
    for clients in (1, 4):
        for size in (64, 1024):
            scenarios.append((
                "rpc_clients{}_size{}".format(clients, size),
                ["--clients", str(clients), "--calls", str(calls),
                 "--size", str(size)],
            ))
    # 重启场景单独一组：成功率的含义变了，不能和稳态混在一起比较。
    scenarios.append((
        "rpc_restart_clients1_size64",
        ["--clients", "1", "--calls", str(calls), "--size", "64", "--restart"],
    ))

    rows = []
    for name, scenario_args in scenarios:
        doc = run_once(exe, out, name, scenario_args)
        row = flatten(name, doc)
        rows.append(row)
        print("{:<28} ok={:>6} timeout={:>4} error={:>4} qps={:>8.1f} "
              "p50={:>8.0f}us".format(name, row["ok"], row["timeout"],
                                      row["error"], row["qps"], row["p50_us"]))

    write_csv(out / "summary-rpc.csv", rows)
    write_markdown(out / "summary-rpc.md", rows)
    print("wrote {} scenarios to {}".format(len(rows), out))
    return 0


if __name__ == "__main__":
    sys.exit(main())
