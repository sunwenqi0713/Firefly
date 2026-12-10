#!/usr/bin/env python3
"""跨进程基准驱动：拉起两个进程（发布/订阅、服务/调用方），合并成一条结果。

用法：
  bench_cross.py <bench_pubsub> <bench_rpc> <out-dir> [--quick]

产物：
  <out>/raw/cross_pubsub_*.json   合并后的 Pub/Sub 结果
  <out>/raw/cross_rpc_*.json      合并后的 RPC 结果
  <out>/cross-summary.csv / .md   一行一个跨进程场景

为什么由脚本合并：两个进程各自只能看到自己那一半（发布端知道发了多少，
订阅端知道收到多少）。把"本地接受"当送达是最常见的误读，所以这里强制
把两侧的结果拼到同一条记录里，缺失一半就判失败而不是猜。

跨进程延迟只在本机有意义：publisher 的 sent_ns 与 subscriber 的
steady_clock 在同一台机器上才可比，报告里标注 same-host。
"""

import csv
import json
import pathlib
import subprocess
import sys
import threading

PUBSUB_SCENARIOS = [
    # (size, rate, subscribers, slow, duration)
    (64, 1000, 1, 0, 5.0),
    (1024, 0, 1, 0, 5.0),
    (1024, 0, 4, 0, 5.0),
    (1024, 0, 4, 2, 5.0),
]

RPC_SCENARIOS = [
    # (clients, calls, size)
    (1, 500, 64),
    (4, 500, 64),
    (4, 300, 1024),
]


class MarkerReader(threading.Thread):
    """后台读 stderr，等某一行出现；其余行回显，便于失败时定位。"""

    def __init__(self, stream, marker, sink):
        super().__init__(daemon=True)
        self._stream = stream
        self._marker = marker
        self._sink = sink
        self.found = threading.Event()

    def run(self):
        for line in self._stream:
            text = line.decode("utf-8", errors="replace").rstrip()
            if self._marker in text:
                self.found.set()
                continue
            if text:
                self._sink.append(text)

    def wait(self, timeout):
        return self.found.wait(timeout)


def wait_exit(proc, name, timeout):
    try:
        code = proc.wait(timeout=timeout)
    except subprocess.TimeoutExpired:
        proc.kill()
        raise SystemExit("{} did not exit within {}s".format(name, timeout))
    if code != 0:
        raise SystemExit("{} exited with {}".format(name, code))


def read_json(path):
    return json.loads(pathlib.Path(path).read_text(encoding="utf-8"))


def cross_pubsub(pubsub_exe, out_dir, size, rate, subscribers, slow, duration):
    tag = "size{}_rate{}_subs{}_slow{}".format(size, rate or "max", subscribers,
                                               slow)
    sub_json = out_dir / "raw" / ("cross_pubsub_{}_sub.json".format(tag))
    pub_json = out_dir / "raw" / ("cross_pubsub_{}_pub.json".format(tag))
    common = ["--mode", "cross", "--channel", "bench/cross",
              "--size", str(size), "--rate", str(rate),
              "--duration", str(duration), "--warmup", "1.0",
              "--subscribers", str(subscribers), "--slow", str(slow)]

    sub = subprocess.Popen([str(pubsub_exe)] + common +
                           ["--role", "sub", "--json", str(sub_json)],
                           stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    reader = MarkerReader(sub.stderr, "BENCH_SUB_READY", [])
    reader.start()
    if not reader.wait(20):
        sub.kill()
        raise SystemExit("subscriber never reported readiness")

    pub = subprocess.Popen([str(pubsub_exe)] + common +
                           ["--role", "pub", "--json", str(pub_json)],
                           stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    wait_exit(pub, "publisher", duration + 60)
    wait_exit(sub, "subscriber", duration + 60)

    pub_doc = read_json(pub_json)
    sub_doc = read_json(sub_json)
    merged = pub_doc
    merged["params"]["mode"] = "cross"
    merged["params"]["role"] = "driver"
    merged["subscribers"] = sub_doc["subscribers"]
    result = merged["result"]
    received = sum(item["received"] for item in sub_doc["subscribers"])
    expected = sum(item["expected"] for item in sub_doc["subscribers"])
    lost = sum(item["lost"] for item in sub_doc["subscribers"])
    window = result["window_s"]
    result["received_total"] = received
    result["expected_total"] = expected
    result["lost_total"] = lost
    result["effective_throughput"] = received / window if window else 0.0
    result["effective_drop_rate"] = lost / expected if expected else 0.0
    merged["notes"] = [
        "publisher and subscribers ran in separate processes",
        "same host only: sent_ns comes from the publisher process clock",
        "cross-process warmup uses a marker frame to align the window",
    ]
    return merged, tag


def cross_rpc(rpc_exe, out_dir, clients, calls, size, service):
    tag = "clients{}_size{}".format(clients, size)
    cli_json = out_dir / "raw" / ("cross_rpc_{}.json".format(tag))
    common = ["--mode", "cross", "--service", service, "--size", str(size)]

    srv = subprocess.Popen([str(rpc_exe)] + common +
                           ["--role", "service", "--serve", "600"],
                           stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    reader = MarkerReader(srv.stderr, "BENCH_SERVICE_READY", [])
    reader.start()
    if not reader.wait(20):
        srv.kill()
        raise SystemExit("service never reported readiness")

    cli = subprocess.Popen([str(rpc_exe)] + common +
                           ["--role", "client", "--clients", str(clients),
                            "--calls", str(calls), "--json", str(cli_json)],
                           stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    try:
        wait_exit(cli, "rpc client", 900)
    finally:
        srv.kill()
        srv.wait(timeout=30)

    doc = read_json(cli_json)
    doc["params"]["mode"] = "cross"
    doc["params"]["role"] = "driver"
    doc["notes"] = [
        "service ran in a separate process",
        "latency is the client-side round trip and is same-host only",
    ]
    return doc, tag


def write_summary(out_dir, rows):
    if not rows:
        return
    # Pub/Sub 与 RPC 的列不同：取并集，缺失项留空，避免把两类场景塞进
    # 同一套字段时丢列或抛 ValueError。
    columns = []
    for row in rows:
        for key in row:
            if key not in columns:
                columns.append(key)
    normalized = [{key: row.get(key, "") for key in columns} for row in rows]
    with (out_dir / "cross-summary.csv").open("w", newline="", encoding="utf-8") as handle:
        writer = csv.DictWriter(handle, fieldnames=columns)
        writer.writeheader()
        writer.writerows(normalized)
    lines = ["| " + " | ".join(columns) + " |",
             "| " + " | ".join("---" for _ in columns) + " |"]
    for row in normalized:
        cells = []
        for column in columns:
            value = row[column]
            cells.append("{:.3f}".format(value) if isinstance(value, float)
                         else str(value))
        lines.append("| " + " | ".join(cells) + " |")
    first = rows[0]
    header = ["# 跨进程基线", "",
              "commit `{}` · {} · {}".format(first["commit"], first["os"],
                                             first["build_type"]), ""]
    (out_dir / "cross-summary.md").write_text(
        "\n".join(header + lines) + "\n", encoding="utf-8")


def main() -> int:
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    quick = "--quick" in sys.argv
    if len(args) != 3:
        print("usage: bench_cross.py <bench_pubsub> <bench_rpc> <out-dir> [--quick]",
              file=sys.stderr)
        return 2
    pubsub_exe, rpc_exe = pathlib.Path(args[0]), pathlib.Path(args[1])
    out_dir = pathlib.Path(args[2])
    (out_dir / "raw").mkdir(parents=True, exist_ok=True)

    scale = 0.2 if quick else 1.0
    rows = []
    for size, rate, subscribers, slow, duration in PUBSUB_SCENARIOS:
        doc, tag = cross_pubsub(pubsub_exe, out_dir, size, rate, subscribers,
                                slow, max(duration * scale, 1.0))
        path = out_dir / "raw" / ("cross_pubsub_{}.json".format(tag))
        path.write_text(json.dumps(doc, ensure_ascii=False, indent=2),
                        encoding="utf-8")
        row = {
            "scenario": "cross_pubsub_{}".format(tag),
            "commit": doc["env"]["commit"],
            "os": doc["env"]["os"],
            "build_type": doc["env"]["build_type"],
            "size": size, "rate": rate, "subscribers": subscribers,
            "slow": slow,
            "sent": doc["result"]["sent"],
            "received": doc["result"]["received_total"],
            "lost": doc["result"]["lost_total"],
            "drop_rate": doc["result"]["effective_drop_rate"],
            "throughput": doc["result"]["effective_throughput"],
        }
        rows.append(row)
        print("{:<44} send={:>8} recv={:>8} drop={:.3f}".format(
            row["scenario"], row["sent"], row["received"], row["drop_rate"]))

    for clients, calls, size in RPC_SCENARIOS:
        scaled_calls = max(int(calls * scale), 20)
        doc, tag = cross_rpc(rpc_exe, out_dir, clients, scaled_calls, size,
                             "bench/cross-echo")
        path = out_dir / "raw" / ("cross_rpc_{}.json".format(tag))
        path.write_text(json.dumps(doc, ensure_ascii=False, indent=2),
                        encoding="utf-8")
        row = {
            "scenario": "cross_rpc_{}".format(tag),
            "commit": doc["env"]["commit"],
            "os": doc["env"]["os"],
            "build_type": doc["env"]["build_type"],
            "clients": clients,
            "calls": doc["result"]["calls"],
            "ok": doc["result"]["ok"],
            "timeout": doc["result"]["timeout"],
            "error": doc["result"]["error"],
            "qps": doc["result"]["qps"],
            "p99_us": doc["result"]["latency_us"]["p99"],
        }
        rows.append(row)
        print("{:<44} ok={:>6} timeout={:>4} qps={:.1f}".format(
            row["scenario"], row["ok"], row["timeout"], row["qps"]))

    write_summary(out_dir, rows)
    print("wrote {} cross-process scenarios to {}".format(len(rows), out_dir))
    return 0


if __name__ == "__main__":
    sys.exit(main())
