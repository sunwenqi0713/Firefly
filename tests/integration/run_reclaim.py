#!/usr/bin/env python3
"""Require the primary to reclaim records whose owner connection died.

Usage:
  run_reclaim.py <helper>

Sequence:
  1. registry_primary_hold   -> becomes primary, stays alive
  2. registry_client_hold 0  -> a second process registers two records, then
     registry_client_hold 1     a third one does the same; both never unregister
  3. registry_reclaim_probe  -> must see all four records
  4. client 0 is killed with SIGKILL / TerminateProcess (no cleanup runs)
  5. the same probe must see client 0's records disappear, client 1's records
     stay, and the Watch snapshot for client 0 become empty

Step 5 is the assertion: today the primary keeps the records forever, because
nothing ties a registration to the REP connection it arrived on. The record is
still discoverable, so a late reader can dial a dead endpoint. The second client
guards the opposite failure mode: reclaiming by name, or clearing the whole
table, would delete a live process's records too.

Discovery REP/PUB addresses come from FIREFLY_DISCOVERY_*_URL supplied by CTest.
"""

import subprocess
import sys
import threading
import time


class Helper:
    def __init__(self, exe, *args):
        self.mode = " ".join(args)
        self.out = bytearray()
        self.exited = threading.Event()
        self.proc = subprocess.Popen(
            [exe, *args], stdout=subprocess.PIPE, stderr=subprocess.STDOUT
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
    if len(sys.argv) != 2:
        print("run_reclaim: bad arguments", file=sys.stderr)
        return 2
    exe = sys.argv[1]

    helpers = []
    started = time.monotonic()

    def elapsed():
        return time.monotonic() - started

    def fail(reason):
        print("run_reclaim: {} (t={:.1f}s)".format(reason, elapsed()),
              file=sys.stderr)
        dump(helpers)
        return 1

    primary = Helper(exe, "registry_primary_hold")
    helpers.append(primary)
    clients = []
    probe = None

    try:
        if not primary.wait_marker("PRIMARY_HOLD_READY", 15):
            return fail("primary never became ready")
        print("run_reclaim: primary ready (t={:.1f}s)".format(elapsed()))

        for index in (0, 1):
            client = Helper(exe, "registry_client_hold", str(index))
            clients.append(client)
            helpers.append(client)
        for index, client in enumerate(clients):
            if not client.wait_marker("CLIENT_HOLD_READY {}".format(index), 15):
                return fail("client {} never registered its records".format(
                    index))
        print("run_reclaim: both clients registered (t={:.1f}s)".format(
            elapsed()))

        # 订阅与对账先稳定，避免把建链期的抖动当成"记录消失"。
        time.sleep(1.0)

        probe = Helper(exe, "registry_reclaim_probe")
        helpers.append(probe)
        if not probe.wait_marker("RECLAIM_BOTH_VISIBLE", 20):
            return fail("probe never saw all four records")
        print("run_reclaim: probe saw all records (t={:.1f}s)".format(
            elapsed()))

        clients[0].kill()
        killed_at = elapsed()
        print("run_reclaim: client 0 killed (t={:.1f}s)".format(killed_at))

        if not probe.wait_marker("RECLAIMED_OK", 25):
            for marker, reason in (
                ("RECLAIM_COLLATERAL", "reclaim also deleted the live "
                                       "client's records"),
                ("RECLAIM_WATCH_STALE", "watch snapshot kept the dead "
                                        "connection's record"),
                ("RECLAIM_FAIL", "the primary kept records from the dead "
                                 "connection"),
            ):
                if probe.has(marker):
                    return fail("{} ({})".format(reason, marker))
            return fail("the dead connection's records were not reclaimed "
                        "after {:.1f}s".format(elapsed() - killed_at))
        print("run_reclaim: reclaimed after {:.1f}s (t={:.1f}s)".format(
            elapsed() - killed_at, elapsed()))

        if primary.exited.is_set():
            return fail("the primary exited instead of reclaiming")
        if clients[1].exited.is_set():
            return fail("the second client exited unexpectedly")
    finally:
        for h in helpers:
            h.kill()

    print("run_reclaim: connection-owned reclaim OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
