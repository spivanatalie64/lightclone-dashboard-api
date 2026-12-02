#!/usr/bin/env python3
"""Precise CPU/RSS measurement of the clone using a cgroup v2 leaf.

Runs the clone inside its own cgroup so cpu.stat accounts the server
parent AND its per-connection children exactly. The fake Docker server
and the load generator run outside the cgroup and are not counted.

Usage: python3 tests/measure_cpu.py [path-to-binary] [requests]
Requires: permission to create a cgroup (root in a container/VM).
"""

import os
import subprocess
import sys
import threading
import time
import urllib.request

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import run_tests as rt  # fixture + fake docker server

BIN = sys.argv[1] if len(sys.argv) > 1 else "./dashboard-api"
NREQ = int(sys.argv[2]) if len(sys.argv) > 2 else 1000
CG = "/sys/fs/cgroup/lcmeas-dashboard-api"
PORT = 13155
SOCK = "/tmp/dashboard-api-measure-docker.sock"


def cg_usage_usec():
    with open(CG + "/cpu.stat") as f:
        for line in f:
            if line.startswith("usage_usec"):
                return int(line.split()[1])
    raise RuntimeError("no usage_usec")


def tree_rss_kb(root_pid):
    return rt.tree_rss_kb(root_pid)


def main():
    os.makedirs(CG, exist_ok=True)
    if os.path.exists(SOCK):
        os.unlink(SOCK)
    server = rt.FakeDocker(SOCK, rt.Handler)
    threading.Thread(target=server.serve_forever, daemon=True).start()

    env = dict(os.environ, PORT=str(PORT), DOCKER_SOCKET=SOCK,
               HOST_LABEL=rt.LABEL)
    # launcher shell enters the cgroup BEFORE exec, so the daemon's
    # pre-forked workers are born inside it and accounted too
    launcher = "echo $$ > %s/cgroup.procs; exec %s" % (
        CG, os.path.abspath(BIN))
    proc = subprocess.Popen(["/bin/sh", "-c", launcher], env=env,
                            stdout=subprocess.DEVNULL,
                            stderr=subprocess.DEVNULL, start_new_session=True)
    try:
        # wait until answering
        for _ in range(100):
            try:
                urllib.request.urlopen(
                    "http://127.0.0.1:%d/api/containers" % PORT,
                    timeout=2).read()
                break
            except Exception:
                time.sleep(0.05)
        rss_idle = tree_rss_kb(proc.pid)
        for _ in range(20):  # warm-up, outside the measured window
            urllib.request.urlopen(
                "http://127.0.0.1:%d/api/containers" % PORT,
                timeout=5).read()
        u0 = cg_usage_usec()
        t0 = time.time()
        for _ in range(NREQ):
            urllib.request.urlopen(
                "http://127.0.0.1:%d/api/containers" % PORT,
                timeout=5).read()
        wall = time.time() - t0
        u1 = cg_usage_usec()
        cpu_ms_per_req = (u1 - u0) / 1000.0 / NREQ
        print("requests: %d" % NREQ)
        print("clone CPU total: %.3f s (%.4f ms/request)" % ((u1 - u0) / 1e6, cpu_ms_per_req))
        print("wall: %.2f s (%.3f ms/request end-to-end incl. client+fixture)"
              % (wall, wall * 1000.0 / NREQ))
        print("clone idle VmRSS (whole tree): %d kB" % rss_idle)
    finally:
        rt.kill_tree(proc)
        server.shutdown()


if __name__ == "__main__":
    main()
