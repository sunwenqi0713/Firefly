#!/usr/bin/env python3
"""Kill the discovery primary and require a follower to take over.

Usage:
  run_failover.py <helper> [followers]

Sequence:
  1. registry_primary_hold  -> becomes primary, registers W1, stays alive
  2. registry_follower_hold -> registers W2, then watches the primary (1..N)
  3. the primary is killed with SIGKILL / TerminateProcess (no cleanup runs)
  4. a follower must observe the loss, then serve queries locally again
  5. registry_probe -> started afterwards, must discover W2 from the new primary

Step 5 is the real assertion: a fresh process that finds no one listening would
win the port itself and end up with an empty table, so it could not see W2.
With two followers, exactly one may be promoted; the other must stay alive as a
follower instead of wedging or exiting.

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


def dump(helpers):
    for h in helpers:
        sys.stdout.write("----- {} (exit={}) -----\n".format(
            h.mode, h.proc.returncode))
        sys.stdout.write(h.text())


def main() -> int:
    if len(sys.argv) not in (2, 3):
        print("run_failover: bad arguments", file=sys.stderr)
        return 2
    exe = sys.argv[1]
    follower_count = int(sys.argv[2]) if len(sys.argv) == 3 else 1

    helpers = []
    started = time.monotonic()

    def elapsed():
        return time.monotonic() - started

    def fail(reason):
        print("run_failover: {} (t={:.1f}s)".format(reason, elapsed()),
              file=sys.stderr)
        dump(helpers)
        return 1

    primary = Helper(exe, "registry_primary_hold")
    helpers.append(primary)
    followers = []
    probe = None

    try:
        if not primary.wait_marker("PRIMARY_HOLD_READY", 15):
            return fail("primary never became ready")
        print("run_failover: primary ready (t={:.1f}s)".format(elapsed()))

        for _ in range(follower_count):
            follower = Helper(exe, "registry_follower_hold")
            followers.append(follower)
            helpers.append(follower)
        for follower in followers:
            if not follower.wait_marker("FOLLOWER_HOLD_READY", 15):
                return fail("a follower never registered")
        print("run_failover: {} follower(s) ready (t={:.1f}s)".format(
            follower_count, elapsed()))

        # 让订阅与对账先稳定，避免把建链期的失败当成失联。
        time.sleep(1.5)

        primary.kill()
        killed_at = elapsed()
        print("run_failover: primary killed (t={:.1f}s)".format(killed_at))

        # 每个 follower 都应察觉主实例消失；只要求至少一个先到，其余在这里
        # 一并等待，避免把"察觉慢"误判成"没察觉"。
        for index, follower in enumerate(followers):
            if not follower.wait_marker("FOLLOWER_SAW_PRIMARY_LOST", 15):
                return fail("follower #{} never noticed the primary was gone"
                            .format(index))
        print("run_failover: loss detected (t={:.1f}s)".format(elapsed()))

        promoted = []
        deadline = time.monotonic() + 15
        while time.monotonic() < deadline and not promoted:
            promoted = [f for f in followers if f.has("FOLLOWER_PROMOTED")]
            time.sleep(0.05)
        if not promoted:
            return fail("no follower took over the registry")
        print("run_failover: took over after {:.1f}s (t={:.1f}s)".format(
            elapsed() - killed_at, elapsed()))

        if follower_count > 1:
            # 成交之后再看 3 秒：当选者应保持唯一，落败者不得也宣称当选。
            time.sleep(3)
            promoted = [f for f in followers if f.has("FOLLOWER_PROMOTED")]
            if len(promoted) != 1:
                return fail("{} followers claimed the primary role".format(
                    len(promoted)))
            for index, follower in enumerate(followers):
                if follower not in promoted and follower.exited.is_set():
                    return fail("follower #{} exited instead of staying a "
                                "follower".format(index))
            print("run_failover: exactly one of {} followers promoted".format(
                follower_count))

        probe = Helper(exe, "registry_probe")
        helpers.append(probe)
        if not probe.wait_marker("PROBE_OK", 25):
            return fail("a new process could not discover the follower record")
        print("run_failover: probe found the record (t={:.1f}s)".format(
            elapsed()))
    finally:
        for h in helpers:
            h.kill()

    print("run_failover: failover OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
