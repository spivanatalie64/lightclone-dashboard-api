#!/usr/bin/env python3
"""Staging verification for dashboard-api.

Stands up a fake Docker Engine API on a unix socket (a canned
/containers/json payload, served both Content-Length and chunked),
runs the clone against it, and checks:

  * feature parity: GET /api/containers output equals the reference
    transform of the fixture (the exact field mapping the original
    Node service performs), parsed-JSON equality;
  * unknown route -> 404 with the Express-style "Cannot GET" page;
  * docker socket missing -> 500 with a {"error": ...} JSON body;
  * footprint: resident memory of the idle clone, wall time and
    system-CPU estimate for a burst of requests.

Usage: python3 tests/run_tests.py [path-to-binary]
Exit code 0 = all checks pass.
"""

import json
import os
import signal
import socket
import socketserver
import subprocess
import sys
import threading
import time
import urllib.request
import urllib.error

BIN = sys.argv[1] if len(sys.argv) > 1 else "./dashboard-api"
LABEL = "test-label"
PORT = 13099
SOCK = "/tmp/dashboard-api-test-docker.sock"


def make_fixture():
    containers = []
    for i in range(53):
        c = {
            "Id": ("%064x" % (0xABC000 + i)),
            "Names": ["/svc-%02d" % i],
            "Image": "example/image:%d" % i,
            "ImageID": "sha256:%064x" % (0xDEF000 + i),
            "Command": "/entry.sh --serve",
            "Created": 1764633600 + i,
            "Ports": [],
            "Labels": {"com.example.tier": "backend"},
            "State": "running",
            "Status": "Up %d hours" % (i % 12 + 1),
            "HostConfig": {"NetworkMode": "bridge"},
            "NetworkSettings": {"Networks": {"bridge": {
                "NetworkID": "n%063d" % i, "IPAddress": "172.17.0.%d" % (2 + i)}}},
            "Mounts": [],
        }
        if i % 3 == 0:
            c["Ports"] = [{"IP": "0.0.0.0", "PrivatePort": 8000 + i,
                           "PublicPort": 9000 + i, "Type": "tcp"},
                          {"IP": "::", "PrivatePort": 8000 + i,
                           "PublicPort": 9000 + i, "Type": "tcp"}]
        if i == 5:
            c["State"] = "exited"
            c["Status"] = "Exited (0) 3 days ago"
            c["Ports"] = []
        if i == 7:
            # trap keys at depth >= 2 must NOT be picked up as fields
            c["Labels"] = {"Ports": "trap", "Status": "trap",
                           "note": "a\"b\\c <tag> & stuff"}
        containers.append(c)
    return containers


FIXTURE = make_fixture()
FIXTURE_BODY = json.dumps(FIXTURE, separators=(",", ":")).encode()


def reference_transform():
    return [{"Id": c["Id"], "Names": c["Names"], "Status": c["Status"],
             "Ports": c["Ports"], "Host": LABEL} for c in FIXTURE]


class FakeDocker(socketserver.UnixStreamServer):
    mode = "length"  # or "chunked"
    daemon_threads = True

    def get_request(self):
        conn, _ = self.socket.accept()
        return conn, ("local", 0)


class Handler(socketserver.BaseRequestHandler):
    def handle(self):
        data = b""
        while b"\r\n\r\n" not in data:
            chunk = self.request.recv(4096)
            if not chunk:
                return
            data += chunk
        if self.server.mode == "chunked":
            out = [b"HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                   b"Transfer-Encoding: chunked\r\nConnection: close\r\n\r\n"]
            body = FIXTURE_BODY
            for i in range(0, len(body), 997):
                part = body[i:i + 997]
                out.append(("%x\r\n" % len(part)).encode() + part + b"\r\n")
            out.append(b"0\r\n\r\n")
            self.request.sendall(b"".join(out))
        else:
            self.request.sendall(
                b"HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                b"Content-Length: " + str(len(FIXTURE_BODY)).encode() +
                b"\r\nConnection: close\r\n\r\n" + FIXTURE_BODY)


def start_clone(sock_path, port):
    env = dict(os.environ, PORT=str(port), DOCKER_SOCKET=sock_path,
               HOST_LABEL=LABEL)
    proc = subprocess.Popen([BIN], env=env, stdout=subprocess.DEVNULL,
                            stderr=subprocess.DEVNULL, start_new_session=True)
    for _ in range(100):
        try:
            with urllib.request.urlopen(
                    "http://127.0.0.1:%d/api/containers" % port, timeout=2):
                return proc
        except urllib.error.HTTPError:
            return proc  # any HTTP response means it is answering
        except Exception:
            if proc.poll() is not None:
                raise RuntimeError("clone exited during startup")
            time.sleep(0.05)
    raise RuntimeError("clone did not start answering")


def kill_tree(proc):
    try:
        os.killpg(proc.pid, signal.SIGTERM)
    except Exception:
        pass
    try:
        proc.wait(timeout=5)
    except Exception:
        try:
            os.killpg(proc.pid, signal.SIGKILL)
        except Exception:
            pass


def get(port, path):
    try:
        with urllib.request.urlopen("http://127.0.0.1:%d%s" % (port, path),
                                    timeout=10) as r:
            return r.status, r.headers.get_content_type(), r.read()
    except urllib.error.HTTPError as e:
        return e.code, e.headers.get_content_type(), e.read()


def proc_rss_kb(pid):
    try:
        with open("/proc/%d/status" % pid) as f:
            for line in f:
                if line.startswith("VmRSS:"):
                    return int(line.split()[1])
    except Exception:
        return -1
    return -1


def tree_rss_kb(root_pid):
    """Sum VmRSS of root_pid and all its descendants."""
    ppid = {}
    for name in os.listdir("/proc"):
        if not name.isdigit():
            continue
        try:
            with open("/proc/%s/stat" % name) as f:
                parts = f.read().rsplit(")", 1)[1].split()
            ppid[int(name)] = int(parts[1])
        except Exception:
            continue
    total = 0
    frontier = [root_pid]
    seen = set()
    while frontier:
        pid = frontier.pop()
        if pid in seen:
            continue
        seen.add(pid)
        total += max(proc_rss_kb(pid), 0)
        frontier += [p for p, pp in ppid.items() if pp == pid]
    return total


def total_cpu_jiffies():
    with open("/proc/stat") as f:
        parts = f.readline().split()[1:]
    return sum(int(x) for x in parts)


def main():
    failures = []

    def check(name, cond, detail=""):
        print("%s %s %s" % ("PASS" if cond else "FAIL", name, detail))
        if not cond:
            failures.append(name)

    if os.path.exists(SOCK):
        os.unlink(SOCK)
    server = FakeDocker(SOCK, Handler)
    threading.Thread(target=server.serve_forever, daemon=True).start()

    proc = start_clone(SOCK, PORT)
    try:
        rss = tree_rss_kb(proc.pid)
        print("clone idle VmRSS (whole tree): %d kB" % rss)

        for mode in ("length", "chunked"):
            server.mode = mode
            status, ctype, body = get(PORT, "/api/containers")
            got = json.loads(body)
            check("parity[%s] status 200" % mode, status == 200)
            check("parity[%s] content-type json" % mode, ctype == "application/json")
            check("parity[%s] payload equals reference transform" % mode,
                  got == reference_transform(),
                  "(%d containers)" % len(got))

        status, _, body = get(PORT, "/definitely-not-a-route")
        check("404 route", status == 404 and b"Cannot GET /definitely-not-a-route" in body)

        # burst: 500 sequential requests; wall + system CPU estimate
        base_jiffies = total_cpu_jiffies()
        t0 = time.time()
        for _ in range(500):
            s, _, b = get(PORT, "/api/containers")
            assert s == 200
        wall = time.time() - t0
        cpu_s = (total_cpu_jiffies() - base_jiffies) / os.sysconf("SC_CLK_TCK")
        print("burst: 500 requests in %.2fs wall (%.2f ms/req), "
              "system CPU delta ~%.2fs (includes fixture server)"
              % (wall, wall * 1000.0 / 500, cpu_s))
    finally:
        kill_tree(proc)

    # error path: docker socket does not exist
    proc2 = start_clone("/tmp/dashboard-api-no-such.sock", PORT + 1)
    try:
        status, ctype, body = get(PORT + 1, "/api/containers")
        ok = status == 500 and ctype == "application/json"
        try:
            ok = ok and "error" in json.loads(body)
        except Exception:
            ok = False
        check("docker-down -> 500 {error}", ok, body[:120].decode("utf-8", "replace"))
    finally:
        kill_tree(proc2)

    server.shutdown()
    print("RESULT: %s" % ("ALL PASS" if not failures else "FAILURES: %s" % failures))
    return 0 if not failures else 1


if __name__ == "__main__":
    sys.exit(main())
