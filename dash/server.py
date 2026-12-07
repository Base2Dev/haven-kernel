#!/usr/bin/env python3
"""Haven Kernel Web Dashboard Server (HTTP + SSE bridge over /tmp/haven.sock)."""

from __future__ import annotations

import argparse
from collections import deque
from http import HTTPStatus
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import mimetypes
import os
from pathlib import Path
import queue
import signal
import socket
import sys
import threading
import time
from typing import Any

DEFAULT_SOCK_PATH = os.environ.get("HAVEN_SOCK_PATH", "/tmp/haven.sock")
DEFAULT_HOST = "127.0.0.1"
DEFAULT_PORT = 8080
STATIC_DIR = Path(__file__).resolve().parent / "static"


def get_storage_stats() -> dict[str, Any]:
    """Return real filesystem usage for the user's home directory."""
    target = os.path.expanduser("~") or "."
    try:
        st = os.statvfs(target)
        total = st.f_blocks * st.f_frsize
        avail = st.f_bavail * st.f_frsize
        used = max(0, total - avail)
        pct = int((used * 100) // total) if total > 0 else 0
        return {
            "used_pct": pct,
            "used_bytes": used,
            "avail_bytes": avail,
            "total_bytes": total,
        }
    except OSError:
        return {"used_pct": 0, "used_bytes": 0, "avail_bytes": 0, "total_bytes": 0}


class KernelStateStore:
    """Thread-safe state aggregator fed by newline-delimited JSON from /tmp/haven.sock."""

    def __init__(self, sock_path: str) -> None:
        self.sock_path = sock_path
        self._lock = threading.Lock()
        self._clients: list[queue.Queue[tuple[str, str]]] = []
        self.connected = False
        self.last_error = ""
        self.algo = "rr"
        self.quantum_ms = 100
        self.switches = 0
        self.queue_pids: list[int] = []
        self.jobs: dict[int, dict[str, Any]] = {}
        self.clean_items: dict[str, dict[str, Any]] = {}
        self.fs_actions: deque[dict[str, Any]] = deque(maxlen=40)
        self.events: deque[dict[str, Any]] = deque(maxlen=120)
        self.quarantine_items = 0
        self.quarantine_bytes = 0
        self.summary_metrics: dict[str, float | None] = {
            "avg_wait_ms": None,
            "avg_turnaround_ms": None,
            "avg_response_ms": None,
        }

    def subscribe(self) -> queue.Queue[tuple[str, str]]:
        q: queue.Queue[tuple[str, str]] = queue.Queue(maxsize=256)
        with self._lock:
            self._clients.append(q)
        return q

    def unsubscribe(self, q: queue.Queue[tuple[str, str]]) -> None:
        with self._lock:
            if q in self._clients:
                self._clients.remove(q)

    def _broadcast_locked(self, event_name: str, payload: str) -> None:
        dead: list[queue.Queue[tuple[str, str]]] = []
        for q in self._clients:
            try:
                q.put_nowait((event_name, payload))
            except queue.Full:
                dead.append(q)
        for q in dead:
            self._clients.remove(q)

    def set_connection(self, connected: bool, error: str = "") -> None:
        with self._lock:
            changed = (self.connected != connected) or (self.last_error != error)
            self.connected = connected
            self.last_error = error
            if changed:
                msg = json.dumps(
                    {
                        "connected": connected,
                        "sock_path": self.sock_path,
                        "error": error,
                        "storage": get_storage_stats(),
                    }
                )
                self._broadcast_locked("status", msg)

    def _recompute_metrics_locked(self) -> None:
        done_jobs = [j for j in self.jobs.values() if j.get("state") == "done"]
        if not done_jobs:
            return
        self.summary_metrics["avg_wait_ms"] = round(
            sum(float(j.get("waiting_ms", 0)) for j in done_jobs) / len(done_jobs), 2
        )
        self.summary_metrics["avg_turnaround_ms"] = round(
            sum(float(j.get("turnaround_ms", 0)) for j in done_jobs) / len(done_jobs), 2
        )

    def apply_event_line(self, raw_line: str) -> None:
        line = raw_line.strip()
        if not line:
            return
        try:
            ev = json.loads(line)
        except json.JSONDecodeError:
            return

        etype = ev.get("type", "")
        action = ev.get("action", "")

        with self._lock:
            self.events.appendleft(ev)

            if etype == "snapshot":
                self.jobs.clear()
                if "algo" in ev:
                    self.algo = str(ev["algo"])
                if "quantum_ms" in ev:
                    self.quantum_ms = int(ev["quantum_ms"])
                if "switches" in ev:
                    self.switches = int(ev["switches"])
                if isinstance(ev.get("queue"), list):
                    self.queue_pids = [int(p) for p in ev["queue"]]
                for j in ev.get("jobs", []):
                    pid = int(j.get("pid", 0))
                    if pid > 0:
                        self.jobs[pid] = dict(j)
                for key in ("avg_wait_ms", "avg_turnaround_ms", "avg_response_ms"):
                    if key in ev and ev[key] is not None:
                        self.summary_metrics[key] = float(ev[key])
                stor = ev.get("storage")
                if isinstance(stor, dict):
                    self.quarantine_items = int(stor.get("quarantine_items", self.quarantine_items))
                    self.quarantine_bytes = int(stor.get("quarantine_bytes", self.quarantine_bytes))

            elif etype == "sched":
                if "algo" in ev:
                    self.algo = str(ev["algo"])
                if "quantum_ms" in ev:
                    self.quantum_ms = int(ev["quantum_ms"])
                if "switches" in ev:
                    self.switches = max(self.switches, int(ev["switches"]))
                if isinstance(ev.get("queue"), list):
                    self.queue_pids = [int(p) for p in ev["queue"]]
                pid = int(ev.get("pid", 0) or 0)
                if pid > 0:
                    job = self.jobs.setdefault(pid, {"pid": pid, "name": f"pid-{pid}", "prio": 5})
                    if "cpu_ms" in ev:
                        job["cpu_ms"] = int(ev["cpu_ms"])
                    if action == "dispatch":
                        for other in self.jobs.values():
                            if other.get("pid") != pid and other.get("state") == "running":
                                other["state"] = "ready"
                        job["state"] = "running"
                    elif action == "preempt":
                        job["state"] = "ready"
                    elif action == "complete":
                        job["state"] = "done"
                    self._recompute_metrics_locked()

            elif etype == "proc":
                pid = int(ev.get("pid", 0) or 0)
                if pid > 0:
                    job = self.jobs.setdefault(pid, {"pid": pid})
                    for fld in ("name", "prio", "state", "cpu_ms", "waiting_ms", "turnaround_ms"):
                        if fld in ev:
                            job[fld] = ev[fld]
                    if action == "exit":
                        job["state"] = "done"
                    elif action == "stop":
                        job["state"] = "stopped"
                    self._recompute_metrics_locked()

            elif etype == "clean" and "path" in ev:
                path = str(ev["path"])
                item = dict(ev)
                if action == "quarantined":
                    item["status"] = "quarantined"
                elif action == "skipped":
                    item["status"] = "skipped"
                else:
                    item["status"] = "scanned"
                self.clean_items[path] = item
                if len(self.clean_items) > 200:
                    oldest_key = next(iter(self.clean_items))
                    del self.clean_items[oldest_key]

            elif etype == "fs":
                self.fs_actions.appendleft(ev)
                b = int(ev.get("bytes", 0) or 0)
                if action == "quarantine":
                    self.quarantine_items += 1
                    self.quarantine_bytes += b
                elif action in ("restore", "purge"):
                    self.quarantine_items = max(0, self.quarantine_items - 1)
                    self.quarantine_bytes = max(0, self.quarantine_bytes - b)

            self._broadcast_locked("kernel", json.dumps(ev))

    def snapshot(self) -> dict[str, Any]:
        with self._lock:
            return {
                "connected": self.connected,
                "sock_path": self.sock_path,
                "error": self.last_error,
                "algo": self.algo,
                "quantum_ms": self.quantum_ms,
                "switches": self.switches,
                "queue": list(self.queue_pids),
                "jobs": sorted(self.jobs.values(), key=lambda j: int(j.get("pid", 0))),
                "metrics": dict(self.summary_metrics),
                "storage": {
                    **get_storage_stats(),
                    "quarantine_items": self.quarantine_items,
                    "quarantine_bytes": self.quarantine_bytes,
                },
                "clean_items": list(reversed(list(self.clean_items.values())))[:80],
                "fs_actions": list(self.fs_actions),
                "events": list(self.events),
            }


def socket_reader_loop(store: KernelStateStore, stop_event: threading.Event) -> None:
    """Continuously connects to /tmp/haven.sock and streams newline-delimited JSON events."""
    while not stop_event.is_set():
        sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        sock.settimeout(1.0)
        try:
            sock.connect(store.sock_path)
            store.set_connection(True, "")
            buf = ""
            while not stop_event.is_set():
                try:
                    chunk = sock.recv(4096)
                except TimeoutError:
                    continue
                if not chunk:
                    break
                buf += chunk.decode("utf-8", errors="replace")
                while "\n" in buf:
                    line, buf = buf.split("\n", 1)
                    store.apply_event_line(line)
        except OSError as exc:
            store.set_connection(False, str(exc))
        finally:
            try:
                sock.close()
            except OSError:
                pass
        if not stop_event.is_set():
            store.set_connection(False, f"Waiting for {store.sock_path}")
            stop_event.wait(1.0)


def make_handler(store: KernelStateStore) -> type[BaseHTTPRequestHandler]:
    class DashHandler(BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def log_message(self, format: str, *args: Any) -> None:
            return

        def _send_json(self, code: int, data: Any) -> None:
            body = json.dumps(data).encode("utf-8")
            self.send_response(code)
            self.send_header("Content-Type", "application/json; charset=utf-8")
            self.send_header("Cache-Control", "no-store")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def _serve_static(self, rel_path: str) -> None:
            safe_rel = "index.html" if rel_path in ("", "/") else rel_path.lstrip("/")
            if ".." in safe_rel or "/" in safe_rel:
                self.send_error(HTTPStatus.NOT_FOUND)
                return
            target = STATIC_DIR / safe_rel
            if not target.is_file():
                self.send_error(HTTPStatus.NOT_FOUND)
                return
            ctype, _ = mimetypes.guess_type(str(target))
            body = target.read_bytes()
            self.send_response(HTTPStatus.OK)
            self.send_header("Content-Type", f"{ctype or 'application/octet-stream'}; charset=utf-8")
            self.send_header("Cache-Control", "no-store")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def _serve_sse(self) -> None:
            self.send_response(HTTPStatus.OK)
            self.send_header("Content-Type", "text/event-stream; charset=utf-8")
            self.send_header("Cache-Control", "no-cache")
            self.send_header("Connection", "keep-alive")
            self.end_headers()

            q = store.subscribe()
            try:
                init_payload = json.dumps(store.snapshot())
                self.wfile.write(f"event: state\ndata: {init_payload}\n\n".encode("utf-8"))
                self.wfile.flush()

                while True:
                    try:
                        ev_name, payload = q.get(timeout=10.0)
                        frame = f"event: {ev_name}\ndata: {payload}\n\n".encode("utf-8")
                    except queue.Empty:
                        status_payload = json.dumps(
                            {
                                "connected": store.connected,
                                "sock_path": store.sock_path,
                                "error": store.last_error,
                                "storage": get_storage_stats(),
                            }
                        )
                        frame = f"event: status\ndata: {status_payload}\n\n".encode("utf-8")
                    self.wfile.write(frame)
                    self.wfile.flush()
            except (BrokenPipeError, ConnectionResetError, OSError):
                pass
            finally:
                store.unsubscribe(q)

        def do_GET(self) -> None:  # noqa: N802
            path = self.path.split("?", 1)[0]
            if path == "/api/state":
                self._send_json(HTTPStatus.OK, store.snapshot())
            elif path == "/events":
                self._serve_sse()
            else:
                self._serve_static(path)

    return DashHandler


def main() -> int:
    parser = argparse.ArgumentParser(description="Haven Kernel Web Dashboard (HTTP + SSE)")
    parser.add_argument("--host", default=DEFAULT_HOST, help="Bind host (default: 127.0.0.1)")
    parser.add_argument("--port", type=int, default=DEFAULT_PORT, help="Bind port (default: 8080)")
    parser.add_argument("--sock", default=DEFAULT_SOCK_PATH, help="Unix socket path")
    args = parser.parse_args()

    store = KernelStateStore(args.sock)
    stop_event = threading.Event()
    reader = threading.Thread(target=socket_reader_loop, args=(store, stop_event), daemon=True)
    reader.start()

    server = ThreadingHTTPServer((args.host, args.port), make_handler(store))
    server.daemon_threads = True

    def handle_sig(_signum: int, _frame: Any) -> None:
        stop_event.set()
        threading.Thread(target=server.shutdown, daemon=True).start()

    signal.signal(signal.SIGINT, handle_sig)
    signal.signal(signal.SIGTERM, handle_sig)

    print(
        f"[dash] Serving Haven Kernel Dashboard at http://{args.host}:{args.port} "
        f"(reading {args.sock})",
        flush=True,
    )
    try:
        server.serve_forever()
    finally:
        stop_event.set()
        server.server_close()
        reader.join(timeout=1.0)
    return 0


if __name__ == "__main__":
    sys.exit(main())
