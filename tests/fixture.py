"""仅监听回环的自包含验证环境。所有标题、备份和模块均为模拟数据。"""
from __future__ import annotations

import hashlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
import threading
import time
from urllib.parse import urlparse, parse_qs

REPO = Path(__file__).resolve().parents[1]
SKILL = REPO / "skills/ps5-link/scripts/ps5_link.py"
sys.path.insert(0, str(SKILL.parent))
from ps5_link import Link, Failure

TITLE = "PPSA12345"
NEW = "CUSA56789"
GAME = b"offline fixture, not an installable package\n" * 100
BASE_ORDER = "local/system,local/web-file-mgr,local/pslink"
INITIAL = b"test save 1\n" * 233
UPDATED = b"test save 2\n" * 233


def entry(title: str) -> dict:
    return {"title_id": title, "title_name": "测试样例", "version": "1.0", "installed": True,
            "source_type": "pkg", "mounted": False, "can_uninstall": True, "install_time": "1",
            "content_id": "DEMO-" + title}


class Fixture:
    def __init__(self):
        self.temp = tempfile.TemporaryDirectory(prefix="pslink-unit-")
        self.base = Path(self.temp.name)
        self.state = self.base / "data/ps5-link"
        self.modules = self.base / "data/pldmgr/payloads/local"
        self.save = self.base / "user/home/10000001/savedata_prospero" / TITLE
        self.slots = {}
        self.order = BASE_ORDER
        self.enabled = True
        self.reject_order = False
        self.installed_count_delta = 0
        self.games = [entry(TITLE)]
        self.storage_busy = False
        self.game_job = 0
        self.operations = []
        self.failure = None
        self.services = []
        self.process = None
        self.link = None

    def start(self):
        for d in (self.state / "addons", self.modules, self.save):
            d.mkdir(parents=True)
        for tag in ("clock", "space"):
            (self.state / "addons" / f"pslink{tag}.elf").write_bytes(("fixture-" + tag).encode())
        (self.save / "sdimg_main").write_bytes(INITIAL)
        (self.save / "sdimg_secondary").write_bytes(b"other")
        verified = {"verified": [{"title_id": NEW, "artifact": {"bytes": len(GAME),
                    "sha256": hashlib.sha256(GAME).hexdigest()}}]}
        (self.state / "verified-games.json").write_text(json.dumps(verified), encoding="utf-8")
        with socket.socket() as sock:
            sock.bind(("127.0.0.1", 0))
            port = sock.getsockname()[1]
        (self.state / "peers.txt").write_text(f"port={port}\n127.0.0.1\n", encoding="utf-8")
        for backend in (18084, 18101):
            service = ThreadingHTTPServer(("127.0.0.1", backend), self.handler())
            threading.Thread(target=service.serve_forever, daemon=True).start()
            self.services.append(service)
        self.link = Link(f"127.0.0.1:{port}", 10)
        self.process = subprocess.Popen([REPO / "target/ps5-link/host-test"], cwd=self.base)
        for _ in range(60):
            if self.process.poll() is not None:
                raise RuntimeError(f"本地应用异常退出 {self.process.returncode}")
            try:
                if self.link.health()["simulation"]:
                    return self
            except Failure:
                time.sleep(0.05)
        raise TimeoutError("本机模拟服务未启动")

    def close(self):
        if self.process and self.process.poll() is None:
            try:
                p = self.link.change("exit", {}, None)
                self.link.change("exit", {}, p["confirm"])
                self.process.wait(4)
            except (Failure, subprocess.TimeoutExpired):
                self.process.terminate()
                self.process.wait(5)
        for server in self.services:
            server.shutdown()
            server.server_close()
        self.temp.cleanup()

    def handler(self):
        context = self

        class Handler(BaseHTTPRequestHandler):
            def log_message(self, *_):
                pass

            def do_POST(self):
                self.handle_request()

            def do_GET(self):
                self.handle_request()

            def handle_request(self):
                parsed = urlparse(self.path)
                args = {k: v[0] for k, v in parse_qs(parsed.query).items()}
                body = self.rfile.read(int(self.headers.get("Content-Length", 0)))
                try:
                    if self.server.server_port == 18084:
                        assert self.headers["X-PLDMGR-Request"] == "1"
                        result = context.pm(parsed.path, args, body)
                    else:
                        result = context.library(parsed.path, json.loads(body))
                    content = result if isinstance(result, bytes) else json.dumps(result, ensure_ascii=False).encode()
                    self.send_response(200)
                except Exception as exc:
                    context.failure = exc
                    content = b"{}"
                    self.send_response(400)
                self.send_header("Content-Length", str(len(content)))
                self.send_header("Connection", "close")
                self.end_headers()
                self.wfile.write(content)
        return Handler

    def pm(self, route, args, body):
        self.operations.append(route)
        if route == "/version":
            return b"0.6.6"
        if route == "/list_payloads":
            return {"items": list(self.slots.values())}
        if route == "/get_config":
            return {"AUTOLOAD_ENABLED": self.enabled, "AUTOLOAD_LIST": self.order, "unrelated": "keep"}
        if route == "/set_config":
            obj = json.loads(body)
            assert set(obj) == {"AUTOLOAD_ENABLED", "AUTOLOAD_LIST"} and obj["AUTOLOAD_ENABLED"] is self.enabled
            if not self.reject_order:
                self.order = obj["AUTOLOAD_LIST"]
            return b"OK"
        if route.startswith("/manage:"):
            tag = args.get("filename", args.get("slot", "").split("/")[-1]).split(".")[0]
            assert tag in ("pslinkclock", "pslinkspace", "timer")
            dest = self.modules / tag
            key = "local/" + tag
            if route == "/manage:check":
                return {"key": tag, "folder_exists": dest.exists(), "file_exists": dest.exists(),
                        "existing": self.slots.get(key)}
            if route == "/manage:upload":
                assert args["mode"] == "new"
                assert body == (self.state / ("files" if tag == "timer" else "addons") / args["filename"]).read_bytes()
                dest.mkdir()
                (dest / args["filename"]).write_bytes(body)
                (dest / "meta.json").write_bytes(b"{}")
                self.slots[key] = {"slot": key, "kind": "local", "filename": args["filename"],
                                   "path": "./data/pldmgr/payloads/" + key + "/" + args["filename"]}
                return b"OK"
            if route == "/manage:delete":
                assert key not in self.order.split(",")
                for f in (dest / (tag + ".elf"), dest / "meta.json"):
                    f.unlink()
                dest.rmdir()
                self.slots.pop(key)
                return b"OK"
        if route.startswith("/loadpayload:local/"):
            tag = route.split("/")[-1]
            assert "local/" + tag in self.slots
            if tag == "timer":
                return b"OK"
            request = self.state / (tag + ".request")
            token = request.read_text(encoding="utf-8")
            request.unlink()
            (self.state / (tag + ".json")).write_text(json.dumps({"nonce": token, "value": 123}), encoding="utf-8")
            return b"OK"
        raise AssertionError(route)

    def library(self, route, body):
        self.operations.append(route)
        assert route.startswith("/api/v1/")
        if route == "/api/v1/version":
            return {"status": 0, "api_version": 1, "capabilities": ["list_games", "pkg_install", "uninstall_game"]}
        if route == "/api/v1/games":
            return {"status": 0, "count": len(self.games) + self.installed_count_delta, "games": self.games}
        if route == "/api/v1/games/storage/status":
            return {"status": 0, "job_id": self.game_job, "state": "done" if self.game_job else "idle",
                    "title_id": NEW if self.game_job else "", "active": self.storage_busy,
                    "progress_percent": 37.25 if self.storage_busy else 100.0}
        if route == "/api/v1/packages/queue":
            assert body == {"action": "status"}
            return {"status": 0, "queue_running": False, "queue_completed": 0, "queue_total": 0}
        if route == "/api/v1/packages/install":
            assert body == {"path": "./data/ps5-link/files/" + NEW + ".pkg"}
            assert (self.state / "files" / (NEW + ".pkg")).read_bytes() == GAME
            assert len(self.games) == 1
            self.games.append(entry(NEW))
            self.game_job += 1
            return {"status": 0, "job_id": self.game_job}
        if route == "/api/v1/games/uninstall":
            assert body == {"title_id": NEW}
            self.games = [game for game in self.games if game["title_id"] != NEW]
            return {"status": 0}
        raise AssertionError(route)


if __name__ == "__main__":
    fixture = Fixture()
    try:
        fixture.start()
        print(fixture.link.address, flush=True)
        fixture.process.wait(120)
    finally:
        fixture.close()
