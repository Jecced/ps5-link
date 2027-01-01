"""验证同一份 Skill 在 Windows 和 Linux 下的行为。仅在回环地址上启动临时测试端。"""
from __future__ import annotations

import hashlib
from http.server import BaseHTTPRequestHandler, HTTPServer
import json
import os
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from unittest.mock import patch

SKILL = Path(os.environ.get("PS5_LINK_SKILL_PATH", Path(__file__).resolve().parents[1] / "skills/ps5-link"))
SCRIPT = SKILL / "scripts/ps5_link.py"
sys.path.insert(0, str(SCRIPT.parent))
import ps5_link as api

TITLE = "PPSA12345"
SAMPLE = "测试样例 🎮\n".encode() * 20000


class Mock(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_POST(self):
        state = self.server.state
        body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        state.requests.append((self.path, self.headers["Host"], self.headers["X-PSLink"], body))
        if self.path == "/v1/health":
            if state.redirect:
                self.send_response(302)
                self.send_header("Location", "https://example.invalid/")
                self.end_headers()
                return
            result = {"service": "ps5-link", "api": 1, "version": state.version,
                      "port": self.server.server_port, "simulation": True, "single_endpoint": state.single_endpoint}
        elif self.path == "/v1/services":
            result = {"game_library": state.library, "payload_manager": True}
        elif self.path == "/v1/game/status":
            result = {"title": TITLE, "running": True, "session": state.session, "name": "本地测试"}
        elif self.path == "/v1/save/pending":
            result = {"pending": state.pending}
        elif self.path in ("/v1/game/list", "/v1/payload/list", "/v1/save/list",
                           "/v1/save/backups", "/v1/file/list"):
            route = self.path[4:]
            key = {"game/list": "games", "payload/list": "installed", "save/list": "saves",
                   "save/backups": "backups", "file/list": "files"}[route]
            result = {"action": route, key: [{"name": "private example"}]}
            if key == "installed":
                result.update(enabled=False, order=["private example"])
        elif self.path in ("/v1/game/launch", "/v1/package/install"):
            if "ticket" in body:
                state.writes += 1
                if state.lost_write:
                    return
                result = {"title": TITLE, "session": 81, "job": 43, "accepted": True,
                          "verified": False, **state.receipt}
            else:
                result = {"action": "preview", "ticket": "c" * 32, "expires_in": 120,
                          "plan": {"title": TITLE, "version": state.game_version}}
        elif self.path == "/v1/package/status":
            if state.lost_status:
                return
            result = {"title": TITLE, "job": 43, "active": False, "state": "done",
                      "registered": True, "verified": True, **state.job}
        elif self.path == "/v1/file/delete":
            state.writes += 1
            if state.lost_write:
                return
            result = {"action":"file/delete","verified":True,"permanent":True,
                      "recursive":body["recursive"],"name":body["path"],"removed":1,**state.receipt}
        elif self.path == "/v1/file/info":
            code = "f"*64 if state.bad_hash else hashlib.sha256(SAMPLE).hexdigest()
            result = {"bytes": len(SAMPLE), "sha256": code, "name": body["name"]}
        elif self.path == "/v1/file/get":
            offset = body["offset"]
            result = {"offset": offset, "data": SAMPLE[offset:offset+api.CHUNK].hex()}
        else:
            result = {"ok": False, "code": "unexpected", "message": "未定义的操作"}
        raw = api.canonical({"ok": True, **result})
        self.send_response(200)
        self.send_header("Content-Length", str(len(raw)))
        self.send_header("Content-Type", "application/json")
        self.end_headers()
        self.wfile.write(raw)


class SkillTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        server = HTTPServer(("127.0.0.1", 0), Mock)
        cls.server = server
        cls.address = f"127.0.0.1:{server.server_port}"
        thread = threading.Thread(target=server.serve_forever, kwargs={"poll_interval": 0.05}, daemon=True)
        thread.start()
        cls.addClassCleanup(server.server_close)
        cls.addClassCleanup(thread.join, 3)
        cls.addClassCleanup(server.shutdown)

    def setUp(self):
        self.server.state = self
        self.redirect = self.lost_write = self.lost_status = self.bad_hash = False
        self.writes = 0
        self.requests = []
        self.session = 81
        self.library = True
        self.pending = False
        self.game_version = "1.0"
        self.version = "0.4.1"
        self.single_endpoint = True
        self.receipt = {}
        self.job = {}
        self.client = api.Link(self.address, 4)

    def tearDown(self):
        for route, host, version, _ in self.requests:
            self.assertTrue(route.startswith("/v1/"))
            self.assertEqual(host, self.address)
            self.assertEqual(version, "2")

    def cli(self, *args, code=0):
        proc = subprocess.run([sys.executable, "-B", SCRIPT, *args], env={**os.environ, "PS5_LINK": self.address},
                              capture_output=True, timeout=10)
        self.assertEqual(proc.returncode, code, proc.stdout.decode() + proc.stderr.decode())
        self.assertNotIn(b"ticket", proc.stdout)
        return json.loads(proc.stdout.decode("utf-8"))

    def test_direct_delete(self):
        result = self.cli("file","delete","temporary.txt")
        self.assertEqual(result["removed"],1)
        self.assertNotIn("confirm",result)
        self.assertEqual([r[0] for r in self.requests],["/v1/health","/v1/file/delete"])
        self.assertEqual(self.requests[-1][-1],{"path":"temporary.txt","recursive":False})
        self.assertEqual(self.writes,1)
        with self.assertRaises(SystemExit):
            api.parser().parse_args(["file","delete","temporary.txt","--apply","a"*64])

    def test_direct_delete_lost_response(self):
        self.lost_write = True
        result = self.cli("file","delete","/data/PPSA12345/logs/sample","-R",code=7)
        self.assertEqual(result["code"],"uncertain")
        self.assertEqual(self.writes,1)
        self.assertTrue(self.requests[-1][-1]["recursive"])

    def test_direct_delete_mismatched_receipt(self):
        self.receipt = {"name":"another.txt"}
        result = self.cli("file","delete","temporary.txt",code=7)
        self.assertEqual(result["code"],"uncertain")
        self.assertEqual(self.writes,1)

    def test_cli_utf8(self):
        self.assertTrue(self.cli("health")["simulation"])
        result = self.cli("game", "status")
        self.assertEqual(result["name"], "本地测试")
        self.assertTrue(result["simulation"])

    def test_targeted_foreground(self):
        same = self.cli("game", "status", "--title", TITLE)
        self.assertEqual((same["running"], same["session"], same["other_foreground"]), (True, 81, False))
        different = self.cli("game", "status", "--title", "CUSA56789")
        self.assertEqual((different["running"], different["session"], different["other_foreground"]),
                         (False, None, True))
        self.assertNotIn(TITLE, json.dumps(different))
        self.session = 0
        self.assertEqual(self.cli("game", "status", "--title", TITLE, code=6)["code"], "service")
        self.assertEqual(self.writes, 0)

    def test_check_is_read_only(self):
        summary = self.cli("check")
        self.assertTrue(summary["simulation"] and summary["read_only"])
        self.assertNotIn("private example", json.dumps(summary))
        self.assertNotIn(self.address, json.dumps(summary))
        self.assertNotIn(TITLE, json.dumps(summary))
        self.assertEqual(summary["counts"]["startup_entries"], 1)
        self.assertEqual([path for path, _, _, _ in self.requests],
                         ["/v1/health", "/v1/services", "/v1/game/status", "/v1/save/pending",
                          "/v1/game/list", "/v1/payload/list", "/v1/save/list", "/v1/save/backups", "/v1/file/list"])
        self.assertTrue(all(not body for _, _, _, body in self.requests))
        self.assertEqual(self.writes, 0)

    def test_check_incomplete(self):
        self.library = False
        missing = self.cli("check", code=6)
        self.assertFalse(missing["game_library"] or missing["ok"])
        self.assertNotIn("counts", missing)
        self.library = True
        self.pending = True
        pending = self.cli("check", code=4)
        self.assertTrue(pending["restore_pending"])
        self.assertNotIn("counts", pending)
        self.assertEqual(self.writes, 0)

    def test_endpoint_only(self):
        connections = []
        connect = socket.socket.connect

        def local_only(sock, target):
            connections.append(target)
            self.assertEqual(target, self.server.server_address)
            return connect(sock, target)

        with patch.object(socket.socket, "connect", local_only):
            args = api.parser().parse_args(["--ps5", self.address, "game", "launch", TITLE])
            preview = api.run(args)
            self.assertEqual(self.writes, 0)
            self.assertEqual(preview["expires_in"], 120)
            self.assertTrue(preview["simulation"])
            args.apply = preview["confirm"]
            self.assertEqual(api.run(args)["title"], TITLE)
        self.assertEqual(len(connections), 6)
        self.assertEqual(self.writes, 1)
        self.assertEqual(set(connections), {self.server.server_address})

    def test_wrong_address(self):
        for address in ("", "host:9220", "127.0.0.1", "127.0.0.1:0", "127.0.0.1:70000",
                        "203.0.113.1:9230", "127.0.0.1:80", "http://127.0.0.1:9230"):
            with self.assertRaises(api.Failure):
                api.Link(address)
        self.assertEqual(self.requests, [])

    def test_wrong_version_or_redirect(self):
        self.version = "0.1.0"
        self.assertEqual(self.cli("game", "status", code=6)["code"], "version")
        self.redirect = True
        self.assertEqual(self.cli("game", "status", code=6)["code"], "service")
        self.assertEqual([x[0] for x in self.requests], ["/v1/health", "/v1/health"])

    def test_connection_errors(self):
        for error, reason in ((ConnectionRefusedError, "refused"), (TimeoutError, "timeout"),
                              (ConnectionResetError, "disconnected"), (OSError, "network")):
            with self.subTest(reason=reason), patch.object(socket.socket, "connect",
                    side_effect=error(self.address)) as connect, self.assertRaises(api.Failure) as caught:
                self.client.health()
            data = caught.exception.data
            self.assertEqual((data["code"], data["operation"], data["reason"]), ("unreachable", "health", reason))
            self.assertNotIn(self.address, json.dumps(data))
            connect.assert_called_once()

    def test_invalid_response(self):
        with patch.object(api.http.client.HTTPResponse, "read", return_value=b"malformed response"):
            with self.assertRaises(api.Failure) as caught:
                self.client.health()
        self.assertEqual(caught.exception.data["code"], "service")
        self.assertNotIn("malformed", str(caught.exception))

    def test_require_single_endpoint(self):
        self.single_endpoint = False
        self.assertEqual(self.cli("game", "launch", TITLE, code=6)["code"], "version")
        self.assertEqual([r[0] for r in self.requests], ["/v1/health"])

    def test_changed_plan(self):
        preview = self.cli("game", "launch", TITLE)
        self.game_version = "2.0"
        result = self.cli("game", "launch", TITLE, "--apply", preview["confirm"], code=4)
        self.assertEqual(result["code"], "stale")
        self.assertEqual(self.writes, 0)

    def test_expired_confirmation(self):
        self.client.health()
        args = {"title": TITLE}
        preview = self.client.change("game/launch", args, None)
        with patch.object(time, "time", return_value=time.time() + 121):
            with self.assertRaises(api.Failure) as err:
                self.client.change("game/launch", args, preview["confirm"])
        self.assertEqual(err.exception.data["code"], "stale")
        self.assertEqual(self.writes, 0)

    def test_lost_receipt(self):
        self.lost_write = True
        preview = self.cli("game", "launch", TITLE)
        result = self.cli("game", "launch", TITLE, "--apply", preview["confirm"], code=7)
        self.assertEqual(result["code"], "uncertain")
        self.assertEqual(self.writes, 1)

    def test_lost_install_status(self):
        self.lost_status = True
        preview = self.cli("game", "install", TITLE)
        result = self.cli("game", "install", TITLE, "--wait", "2", "--apply", preview["confirm"], code=7)
        self.assertEqual(result["code"], "uncertain")
        self.assertEqual(result["job"], 43)
        self.assertEqual(self.writes, 1)

    def test_install_receipt(self):
        for receipt in ({"accepted": False}, {"title": "PPSA54321"}, {"verified": True}, {"job": True}):
            self.receipt = receipt
            preview = self.cli("game", "install", TITLE)
            result = self.cli("game", "install", TITLE, "--apply", preview["confirm"], code=7)
            self.assertEqual(result["code"], "uncertain")
        self.assertEqual(self.writes, 4)
        self.assertFalse(any(r[0] == "/v1/package/status" for r in self.requests))

    def test_install_status_consistency(self):
        args = ("game", "job", "--job", "43", "--title", TITLE)
        for job in ({"job": 42}, {"title": "PPSA54321"}, {"active": True}, {"registered": False},
                    {"state": "failed"}, {"verified": 1}, {"active": 0}):
            self.job = job
            self.assertEqual(self.cli(*args, code=7)["code"], "uncertain")
        for state in ("done", "completed", "success"):
            self.job = {"state": state}
            self.assertTrue(self.cli(*args)["verified"])
        self.assertEqual(self.writes, 0)

    def test_install_wait_mismatched_failure(self):
        self.job = {"verified": False, "state": "failed", "title": "PPSA54321"}
        preview = self.cli("game", "install", TITLE)
        result = self.cli("game", "install", TITLE, "--wait", "2", "--apply", preview["confirm"], code=7)
        self.assertEqual((result["code"], result["job"], result["title"]), ("uncertain", 43, TITLE))
        self.assertEqual(self.writes, 1)

    def test_manifest_offline(self):
        with tempfile.TemporaryDirectory() as d:
            sample = Path(d) / "timer-1.0.elf"
            sample.write_bytes(b"\x7fELF" + b"sample only")
            out = Path(d) / "approved-apps.json"
            args = ("payload", "manifest", "--app", "timer", sample, "--output", out)
            self.assertTrue(self.cli(*args)["offline"])
            rows = json.loads(out.read_bytes())["apps"]
            self.assertEqual(rows[0]["sha256"], hashlib.sha256(sample.read_bytes()).hexdigest())
            self.cli(*args, code=2)
            self.cli("payload", "manifest", "--app", "system", sample, "--output", out, code=2)
            self.assertFalse(self.requests)

    def test_download(self):
        with tempfile.TemporaryDirectory() as folder:
            dest = Path(folder) / "中文 文件.bin"
            self.bad_hash = True
            self.cli("file", "get", "中文.bin", dest, code=5)
            self.assertEqual(list(dest.parent.iterdir()), [])
            self.bad_hash = False
            self.assertTrue(self.cli("file", "get", "中文.bin", dest)["verified"])
            self.assertEqual(dest.read_bytes(), SAMPLE)
            self.cli("file", "get", "中文.bin", dest, code=2)
            self.assertEqual(dest.read_bytes(), SAMPLE)


if __name__ == "__main__":
    for relative in ("SKILL.md", "agents/openai.yaml", "scripts/ps5_link.py"):
        print(hashlib.sha256((SKILL / relative).read_bytes()).hexdigest(), relative, flush=True)
    unittest.main(verbosity=2)
