#!/usr/bin/env python3
"""基准工具的结构 smoke：只验证能跑通、样本非空、JSON 字段完整。

覆盖 pubsub 与 rpc 两个工具；rpc 额外校验"调用数 = ok + timeout + error"
与"延迟样本数 = ok"，这两条最容易在改动统计口径时被写错。

不设性能阈值。阈值需要固定机器与 Release 构建的多轮数据才能定，
在那之前把绝对数字写进 CI 只会制造随机红灯。
"""

import json
import subprocess
import sys


def run(exe, args):
    proc = subprocess.run(
        [exe] + args, stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=180
    )
    if proc.returncode != 0:
        sys.stderr.write(proc.stderr.decode("utf-8", errors="replace"))
        raise SystemExit("bench exited with {}: {}".format(
            proc.returncode, " ".join(args)))
    try:
        return json.loads(proc.stdout.decode("utf-8", errors="replace"))
    except json.JSONDecodeError as exc:
        sys.stderr.write(proc.stdout.decode("utf-8", errors="replace"))
        raise SystemExit("bench output is not valid JSON: {}".format(exc))


def require(condition, message):
    if not condition:
        raise SystemExit("bench smoke: " + message)


def check(doc, expected_subscribers, expected_rate):
    require(doc.get("tool") == "bench_pubsub", "unexpected tool name")
    require(doc.get("schema") == 1, "unexpected schema version")
    env = doc.get("env", {})
    require(env.get("backend") in ("nng", "memory"), "missing backend")
    require(env.get("os"), "missing os")
    require(env.get("cores", 0) > 0, "missing core count")
    params = doc.get("params", {})
    require(params.get("rate") == expected_rate, "rate not echoed")
    subs = doc.get("subscribers", [])
    require(len(subs) == expected_subscribers,
            "expected {} subscribers, got {}".format(expected_subscribers,
                                                     len(subs)))
    result = doc.get("result", {})
    require(result.get("sent", 0) > 0, "no message was sent")
    require(result.get("accepted", 0) > 0, "nothing was accepted")
    require(result.get("window_s", 0) > 0, "empty sampling window")
    received = sum(s.get("received", 0) for s in subs)
    require(received > 0, "no subscriber received a message")
    for sub in subs:
        require(sub.get("drop_rate", 0.0) >= 0.0, "negative drop rate")
        require(sub.get("last_seq", 0) >= sub.get("first_seq", 0),
                "sequence went backwards")
    resources = doc.get("resources", {})
    require(resources.get("after", {}).get("valid") is True,
            "resource sampling is unavailable")
    require(resources["after"].get("threads", 0) > 0, "no threads sampled")
    return received


def check_rpc(doc):
    require(doc.get("tool") == "bench_rpc", "unexpected tool name")
    require(doc.get("schema") == 1, "unexpected schema version")
    env = doc.get("env", {})
    require(env.get("backend") in ("nng", "memory"), "missing backend")
    params = doc.get("params", {})
    result = doc.get("result", {})
    require(result.get("calls", 0) > 0, "no call was attempted")
    require(result["calls"] ==
            result.get("ok", 0) + result.get("timeout", 0) + result.get("error", 0),
            "outcome counters do not add up")
    require(result.get("ok", 0) > 0, "every call failed")
    require(result.get("qps", 0) > 0, "no successful throughput")
    latency = result.get("latency_us", {})
    require(latency.get("samples") == result.get("ok"),
            "latency samples != successful calls")
    require(latency.get("p99", 0) >= latency.get("p50", 0),
            "latency percentiles out of order")
    require(params.get("restart") is False, "smoke must not restart")
    resources = doc.get("resources", {})
    require(resources.get("after", {}).get("valid") is True,
            "resource sampling is unavailable")
    return result["ok"]


def check_scaling(doc, expected_points):
    require(doc.get("tool") == "bench_scaling", "unexpected tool name")
    require(doc.get("schema") == 1, "unexpected schema version")
    params = doc.get("params", {})
    require(params.get("mode") == "inproc", "unexpected mode")
    points = doc.get("points", [])
    require(len(points) == expected_points,
            "expected {} points, got {}".format(expected_points, len(points)))
    for point in points:
        require(point.get("sent", 0) > 0, "scaling point sent nothing")
        require(point.get("window_s", 0) > 0, "scaling point has empty window")
        require(point.get("effective_throughput", 0) >= 0.0,
                "negative throughput")
    return [p["subscribers"] for p in points]


def check_timeout(doc, budgets, rounds, paths):
    require(doc.get("tool") == "bench_timeout", "unexpected tool name")
    require(doc.get("schema") == 1, "unexpected schema version")
    env = doc.get("env", {})
    require(env.get("backend") in ("nng", "memory"), "missing backend")
    results = doc.get("results", [])
    require(len(results) == len(budgets) * len(paths),
            "unexpected timeout result count")
    seen = set()
    for item in results:
        path = item.get("path")
        budget = item.get("budget_ms")
        seen.add((path, budget))
        require(path in paths, "unexpected timeout path")
        require(budget in budgets, "budget not echoed")
        require(item.get("samples") == rounds,
                "timeout sample count mismatch")
        require(item.get("timeout") == rounds,
                "not every sample ended in kTimeout")
        require(item.get("other") == 0, "unexpected non-timeout outcome")
        require(item.get("early") == 0,
                "timeout returned before the budget elapsed")
        late = item.get("late_ms", {})
        require(late.get("max", 0) >= late.get("p99", 0) >= late.get("p50", 0),
                "timeout latency percentiles out of order")
    require(len(seen) == len(results), "duplicate timeout rows")
    return len(results)


def check_soak(doc, expected_rounds_per_phase):
    require(doc.get("tool") == "bench_soak", "unexpected tool name")
    require(doc.get("schema") == 1, "unexpected schema version")
    rounds = doc.get("rounds", [])
    require(len(rounds) == 2 * expected_rounds_per_phase,
            "expected {} soak rounds, got {}".format(
                2 * expected_rounds_per_phase, len(rounds)))
    for item in rounds:
        require(item.get("phase") in ("endpoints", "instances"),
                "unexpected soak phase")
        require(item.get("create_ms", 0) > 0, "soak round created nothing")
        require(item.get("resources_valid") is True,
                "soak resource sampling is unavailable")
        require(item.get("threads", 0) > 0, "soak round sampled no threads")
        require(item.get("rss_bytes", 0) > 0, "soak round sampled no memory")
        # 送达少于发送说明那一轮端点其实没跑起来：soak 工具自己会以非零退出码
        # 失败，这里再断一次，防止退出码被 ctest 吞掉时看不出原因。
        require(item.get("received", 0) >= item.get("sent", 0),
                "soak round delivered less than it sent")
    summary = doc.get("summary", {})
    for phase in ("endpoints", "instances"):
        block = summary.get(phase, {})
        require(block.get("rounds") == expected_rounds_per_phase,
                "{} summary has wrong round count".format(phase))
        for series in ("rss_bytes", "threads", "handles"):
            entry = block.get(series, {})
            require(entry.get("slope_per_round") is not None,
                    "{} summary misses the {} slope".format(phase, series))
    return [p["phase"] for p in rounds]


def main() -> int:
    if len(sys.argv) not in (3, 4, 5, 6):
        print("usage: bench_smoke.py <firefly_bench_pubsub> <firefly_bench_rpc>"
              " [firefly_bench_scaling] [firefly_bench_soak]"
              " [firefly_bench_timeout]", file=sys.stderr)
        return 2
    pubsub_exe, rpc_exe = sys.argv[1], sys.argv[2]
    scaling_exe = sys.argv[3] if len(sys.argv) >= 4 else None
    soak_exe = sys.argv[4] if len(sys.argv) >= 5 else None
    timeout_exe = sys.argv[5] if len(sys.argv) >= 6 else None
    common = ["--size", "64", "--duration", "1", "--warmup", "0.2"]

    single = run(pubsub_exe, ["--rate", "500"] + common)
    received = check(single, 1, 500)
    print("bench smoke: single subscriber received {} messages".format(received))

    multi = run(pubsub_exe, ["--rate", "1000", "--subscribers", "2", "--slow", "1"]
                + common)
    received = check(multi, 2, 1000)
    print("bench smoke: two subscribers received {} messages".format(received))

    calls = check_rpc(run(rpc_exe, ["--clients", "2", "--calls", "50",
                                   "--size", "64"]))
    print("bench smoke: {} rpc calls succeeded".format(calls))

    if scaling_exe:
        doc = run(scaling_exe, ["--counts", "1,2", "--size", "256",
                                "--duration", "0.5", "--warmup", "0.1"])
        counts = check_scaling(doc, 2)
        print("bench smoke: scaling points {} ok".format(counts))

    if soak_exe:
        doc = run(soak_exe, ["--rounds", "2", "--endpoints", "1",
                             "--messages", "3", "--size", "64",
                             "--drain-ms", "500"])
        phases = check_soak(doc, 2)
        print("bench smoke: soak rounds {} ok".format(phases))

    if timeout_exe:
        doc = run(timeout_exe, ["--path", "both", "--budgets", "5,15",
                                "--rounds", "3", "--warmup", "1"])
        rows = check_timeout(doc, [5, 15], 3, ("queue", "wait"))
        print("bench smoke: timeout rows {} ok".format(rows))

    print("bench smoke OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
