#!/usr/bin/env python3
"""End-to-end test for the Haven Kernel Web Dashboard (HTTP + SSE + Unix socket)."""

from __future__ import annotations

import json
import os
from pathlib import Path
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time
import urllib.request

ROOT_DIR = Path(__file__).resolve().parent.parent


def find_free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return int(s.getsockname()[1])


def mock_event_publisher(sock_path: str, ready: threading.Event, stop: threading.Event) -> None:
    if os.path.exists(sock_path):
        os.unlink(sock_path)
    srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    srv.bind(sock_path)
    srv.listen(2)
    srv.settimeout(0.5)
    ready.set()

    now = time.time()
    events = [
        {
            "t": now,
            "seq": 1,
            "type": "proc",
            "action": "spawn",
            "pid": 5001,
            "name": "cpu_burn",
            "prio": 2,
            "state": "ready",
            "cpu_ms": 0,
            "waiting_ms": 0,
            "turnaround_ms": 0,
        },
        {
            "t": now + 0.1,
            "seq": 2,
            "type": "sched",
            "action": "dispatch",
            "pid": 5001,
            "algo": "mlfq",
            "queue": [],
            "quantum_ms": 80,
            "cpu_ms": 120,
            "wait_ms": 45,
            "switches": 1,
        },
        {
            "t": now + 0.2,
            "seq": 3,
            "type": "clean",
            "action": "quarantined",
            "path": "/tmp/demo/old_build.tmp",
            "category": "Temp",
            "bytes": 2048,
            "age": "2 days",
            "age_band": "1-6 days",
            "score": 80,
            "tier": "SAFE",
            "reason": "Passed all safety checks",
        },
        {
            "t": now + 0.3,
            "seq": 4,
            "type": "fs",
            "action": "quarantine",
            "path": "/tmp/demo/old_build.tmp",
            "bytes": 2048,
            "qid": "179000_old_build.tmp",
        },
        {
            "t": now + 0.4,
            "seq": 5,
            "type": "shell",
            "action": "exec",
            "pgid": 5100,
            "stages": 3,
            "bg": False,
            "cmd": "printf 'a\\nb\\n' | sort | tr a-z A-Z",
        },
    ]

    try:
        while not stop.is_set():
            try:
                conn, _ = srv.accept()
            except TimeoutError:
                continue
            with conn:
                for ev in events:
                    conn.sendall((json.dumps(ev) + "\n").encode("utf-8"))
                while not stop.is_set():
                    time.sleep(0.1)
    finally:
        srv.close()
        if os.path.exists(sock_path):
            os.unlink(sock_path)


def main() -> int:
    print("[test_dash] Running Web Dashboard HTTP + SSE + telemetry graph tests...")
    if shutil.which("node"):
        chk = subprocess.run(
            ["node", "--check", str(ROOT_DIR / "dash" / "static" / "app.js")],
            capture_output=True,
            text=True,
        )
        assert chk.returncode == 0, f"app.js syntax error:\n{chk.stderr}"
    opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))
    port = find_free_port()

    with tempfile.TemporaryDirectory(prefix="haven_dash_test_") as tmpdir:
        sock_path = os.path.join(tmpdir, "haven.sock")
        ready = threading.Event()
        stop = threading.Event()
        pub_thread = threading.Thread(
            target=mock_event_publisher, args=(sock_path, ready, stop), daemon=True
        )
        pub_thread.start()
        assert ready.wait(timeout=3.0), "Mock Unix socket server failed to bind"

        dash_proc = subprocess.Popen(
            [
                sys.executable,
                str(ROOT_DIR / "dash" / "server.py"),
                "--host",
                "127.0.0.1",
                "--port",
                str(port),
                "--sock",
                sock_path,
            ],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )

        try:
            base = f"http://127.0.0.1:{port}"
            state = None
            deadline = time.time() + 5.0
            while time.time() < deadline:
                try:
                    with opener.open(f"{base}/api/state", timeout=1.0) as resp:
                        data = json.loads(resp.read().decode("utf-8"))
                        if data.get("connected") and len(data.get("jobs", [])) >= 1:
                            state = data
                            break
                except Exception:
                    time.sleep(0.1)

            assert state is not None, "Dashboard server did not ingest mock socket events"
            assert state["algo"] == "mlfq"
            assert state["switches"] >= 1
            assert isinstance(state.get("timeseries"), list) and len(state["timeseries"]) >= 1
            job = state["jobs"][0]
            assert job["pid"] == 5001
            assert job["cpu_ms"] == 120
            assert job["waiting_ms"] == 45
            assert state["storage"]["quarantine_items"] == 1
            assert len(state["clean_items"]) == 1
            assert len(state.get("fs_actions", [])) == 1
            assert len(state.get("shell_actions", [])) == 1

            # Verify HTML, CSS, JS static assets include the new graph containers & styling
            with opener.open(f"{base}/", timeout=2.0) as resp:
                html = resp.read().decode("utf-8")
                assert resp.status == 200
                assert "chart-throughput" in html
                assert "chart-latency" in html
                assert "chart-clean" in html
                assert "shell-list" in html
                assert "vault-list" in html
                assert "recheck-btn" in html
                assert "banner-recheck-btn" in html

            with opener.open(f"{base}/styles.css", timeout=2.0) as resp:
                css = resp.read().decode("utf-8")
                assert "--bg-canvas: #0a0a0c;" in css
                assert ".graphs-grid" in css

            with opener.open(f"{base}/app.js", timeout=2.0) as resp:
                js = resp.read().decode("utf-8")
                assert "renderThroughputChart" in js
                assert "renderLatencyChart" in js
                assert "renderCleanChart" in js
                assert "recheckConnection" in js

            # Verify SSE /events endpoint streams initial state event
            with opener.open(f"{base}/events", timeout=2.0) as sse:
                first_lines = [sse.readline().decode("utf-8") for _ in range(3)]
                joined = "".join(first_lines)
                assert "event: state" in joined
                assert '"algo": "mlfq"' in joined

            # Verify POST /api/recheck when TUI socket is live
            req = urllib.request.Request(f"{base}/api/recheck", data=b"", method="POST")
            with opener.open(req, timeout=3.0) as resp:
                recheck_ok = json.loads(resp.read().decode("utf-8"))
                assert recheck_ok["connected"] is True
                assert recheck_ok["probe_ok"] is True
                assert recheck_ok["sock_exists"] is True
                assert recheck_ok["is_socket"] is True

            # Stop mock socket and verify POST /api/recheck reports disconnected cleanly
            stop.set()
            pub_thread.join(timeout=2.0)
            req_down = urllib.request.Request(f"{base}/api/recheck", data=b"", method="POST")
            with opener.open(req_down, timeout=3.0) as resp:
                recheck_down = json.loads(resp.read().decode("utf-8"))
                assert recheck_down["connected"] is False
                assert recheck_down["probe_ok"] is False
                assert recheck_down["message"]

            print("  [PASS] Static assets, graph endpoints, recheck API, and /events SSE")
        finally:
            stop.set()
            dash_proc.terminate()
            try:
                dash_proc.wait(timeout=3.0)
            except subprocess.TimeoutExpired:
                dash_proc.kill()
            pub_thread.join(timeout=2.0)

    print("[test_dash] All Web Dashboard checks passed!")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
