#!/usr/bin/env python3
"""A follower must re-register its own records with a newly elected primary.

Usage:
  run_resync.py <helper>

Why this topology: if the surviving follower wins the election, its own record
is already in its table, so nothing needs to be replayed. The gap only shows up
when a *different* process becomes primary — that one has an empty (or stale)
table and never saw the record.

Sequence:
  1. registry_primary_hold  -> primary, registers W1
  2. registry_follower_hold -> follower, registers W2
  3. kill the primary; wait until the follower notices the loss
  4. registry_takeover_hold -> started immediately, wins the port (the follower
     needs three failed probes before campaigning, so it cannot win this race)
  5. the follower must re-register W2 with the new primary (FOLLOWER_RESYNCED)
  6. registry_probe -> must find W2

Without step 5 the new primary serves an empty table and step 6 fails.

Discovery REP/PUB addresses come from FIREFLY_DISCOVERY_*_URL supplied by CTest.
"""

import subprocess
import sys
import threading
import time


class Helper:
    def __init__(self, exe, mode):
        self.mode = mode
        self.out = bytearray()
        self.exited = threading.Event()
        self.proc = subprocess.Popen(
            [exe, mode], stdout=subprocess.PIPE, stderr=subprocess.STDOUT
        )
        self.thread = threading.Thread(target=self._drain)
        self.thread.start()

    def _drain(self):
        assert self.proc.stdout is not None
        for line in iter(self.proc.stdout.readline, b""):
            self.out.extend(line)
        self.proc.wait()
        self.exited.set()

    def text(self):
        return self.out.decode("utf-8", errors="replace")

    def has(self, marker):
        return marker in self.text()

    def wait_marker(self, marker, timeout):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            if marker in self.text():
                return True
            if self.exited.is_set():
                return False
            time.sleep(0.05)
        return False

    def kill(self):
        if self.proc.poll() is None:
            self.proc.kill()
        self.thread.join(timeout=10)


def main() -> int:
    if len(sys.argv) != 2:
        print("run_resync: bad arguments", file=sys.stderr)
        return 2
    exe = sys.argv[1]

    helpers = []
    started = time.monotonic()

    def elapsed():
        return time.monotonic() - started

    def fail(reason):
        print("run_resync: {} (t={:.1f}s)".format(reason, elapsed()),
              file=sys.stderr)
        for h in helpers:
            sys.stdout.write("----- {} (exit={}) -----\n".format(
                h.mode, h.proc.returncode))
            sys.stdout.write(h.text())
        return 1

    primary = Helper(exe, "registry_primary_hold")
    helpers.append(primary)
    follower = None
    takeover = None
    probe = None

    try:
        if not primary.wait_marker("PRIMARY_HOLD_READY", 15):
            return fail("primary never became ready")
        follower = Helper(exe, "registry_follower_hold")
        helpers.append(follower)
        if not follower.wait_marker("FOLLOWER_HOLD_READY", 15):
            return fail("follower never registered")
        time.sleep(1.5)

        primary.kill()
        print("run_resync: primary killed (t={:.1f}s)".format(elapsed()))

        if not follower.wait_marker("FOLLOWER_SAW_PRIMARY_LOST", 15):
            return fail("follower never noticed the primary was gone")
        print("run_resync: loss detected (t={:.1f}s)".format(elapsed()))

        # 等注册中心自己的探活也失败（而不是只看本进程的查询）：只有它失败
        # 过，恢复时才会触发重同步。随后立刻起新进程，趁它还没到竞选阈值。
        if not follower.wait_marker("FOLLOWER_PROBE_FAILED", 15):
            return fail("the registry probe never failed")
        print("run_resync: registry probe failed (t={:.1f}s)".format(elapsed()))

        # 立刻起新进程抢端口：从实例还要再失败两轮才会竞选，因此这一侧必然
        # 先占下监听。新主实例的表是空的，W2 只能靠从实例重同步补上。
        takeover = Helper(exe, "registry_takeover_hold")
        helpers.append(takeover)
        if not takeover.wait_marker("TAKEOVER_READY", 15):
            return fail("the fresh process never became primary")
        print("run_resync: new primary with an empty table (t={:.1f}s)".format(
            elapsed()))

        if follower.has("FOLLOWER_PROMOTED"):
            return fail("the follower won the election; the scenario needs a "
                        "different process to become primary")

        # 先断言行为：新主实例必须能提供 W2。这才是真正要证明的事。
        probe = Helper(exe, "registry_probe")
        helpers.append(probe)
        if not probe.wait_marker("PROBE_OK", 25):
            return fail("the record did not reach the new primary")
        print("run_resync: record visible on the new primary (t={:.1f}s)".format(
            elapsed()))

        # 再看机制：确实是靠从实例重同步补上的，而不是别的路径。
        if not follower.wait_marker("FOLLOWER_RESYNCED", 5):
            return fail("the record appeared but the follower never resynced")
    finally:
        for h in helpers:
            h.kill()

    print("run_resync: resync OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
