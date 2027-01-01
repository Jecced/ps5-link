from __future__ import annotations

import hashlib
import http.client
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch
import zipfile

from fixture import Failure, Fixture, GAME, TITLE, NEW, INITIAL, UPDATED, SKILL, BASE_ORDER, REPO


class FullFlow(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.fixture = Fixture()
        cls.addClassCleanup(cls.fixture.close)
        cls.fixture.start()
        cls.client = cls.fixture.link

    def tearDown(self):
        self.assertIsNone(self.fixture.failure)
        self.assertIsNone(self.fixture.process.poll())

    def call(self, *args, code=0):
        proc = subprocess.run([sys.executable, "-B", SKILL, "--ps5", self.client.address, *args],
                              capture_output=True, timeout=30, encoding="utf-8")
        self.assertEqual(proc.returncode, code, proc.stdout + proc.stderr)
        reply = json.loads(proc.stdout)
        self.assertNotIn("ticket", reply)
        return reply

    def execute(self, *args, result=0):
        reply = self.call(*args,code=result)
        self.assertNotIn("confirm", reply)
        self.assertNotEqual(reply.get("action"), "preview")
        return reply

    def rejected(self, route, body, code):
        with self.assertRaises(Failure) as raised:
            self.client.call(route, body)
        self.assertEqual(raised.exception.data["code"], code)

    def test_00_local_settings_required(self):
        with tempfile.TemporaryDirectory() as root:
            config = Path(root) / "data/ps5-link/peers.txt"
            config.parent.mkdir(parents=True)
            for value in (None, "", "port=9230", "port=80\n127.0.0.1",
                          "203.0.113.1", "port=9230\nport=9231\n127.0.0.1"):
                if value is not None:
                    config.write_text(value, encoding="utf-8")
                result = subprocess.run([REPO / "target/ps5-link/host-test"], cwd=root, timeout=3)
                self.assertEqual(result.returncode, 2)

    def test_00b_read_only_check(self):
        f = self.fixture
        def snapshot():
            return {p.relative_to(f.base): (p.stat().st_mtime_ns, p.read_bytes() if p.is_file() else None)
                    for p in f.base.rglob("*")}
        before = snapshot()
        self.assertFalse((f.state / "files").exists())
        self.assertFalse((f.state / "saves").exists())
        check = self.call("check")
        self.assertTrue(check["read_only"] and check["simulation"] and check["single_endpoint"])
        self.assertEqual(check["counts"], {"applications": 0, "backups": 0, "files": 0,
                                         "games": 1, "saves": 1, "startup_entries": 3})
        self.assertNotIn(TITLE, json.dumps(check))
        self.assertNotIn("web-file-mgr", json.dumps(check))
        self.rejected("save/backup", {"title":TITLE,"preview":True}, "input")
        self.rejected("file/begin", {"name":"unpublished.txt","bytes":0,"sha256":"0"*64,"ticket":"old"}, "input")
        self.assertEqual(snapshot(), before)
        for folder in ("files", "saves"):
            path = f.state / folder
            path.write_bytes(b"keep")
            try:
                self.assertEqual(self.call("check", code=6)["code"], "io")
                self.assertEqual(path.read_bytes(), b"keep")
            finally:
                path.unlink()

    def test_01_health_and_game(self):
        self.assertEqual(self.call("health")["version"], "0.5.5")
        services = self.call("services")
        self.assertTrue(services["payload_manager"] and services["game_library"])
        self.assertEqual([x["title"] for x in self.call("game", "list")["games"]], [TITLE])
        self.assertFalse(self.call("game", "status")["running"])
        self.rejected("game/launch", {"title": "BAD"}, "input")
        self.rejected("game/launch", {"title": NEW}, "not_installed")
        self.rejected("game/launch",{"title":TITLE,"confirm":"0"*64},"input")
        self.assertFalse(self.call("game", "status")["running"])
        running = self.execute("game", "launch", TITLE)
        self.assertEqual(running["title"], TITLE)
        self.assertTrue(running["verified"])
        matched = self.call("game", "status", "--title", TITLE)
        self.assertTrue(matched["running"])
        self.assertEqual(matched["session"], running["session"])
        other = self.call("game", "status", "--title", NEW)
        self.assertFalse(other["running"])
        self.assertTrue(other["other_foreground"])
        self.assertIsNone(other["session"])
        self.rejected("game/close", {"title": TITLE, "session": 777}, "conflict")
        self.rejected("game/launch", {"title": NEW}, "conflict")
        self.rejected("save/backup", {"title": TITLE}, "busy")
        self.assertEqual(self.call("game", "launch", TITLE)["action"], "unchanged")
        self.rejected("game/close", {"title": NEW}, "conflict")
        result = self.execute("game", "close", TITLE)
        self.assertEqual(result["closed"], TITLE)
        self.assertFalse(self.call("game", "status")["running"])
        stopped = self.call("game", "status", "--title", TITLE)
        self.assertFalse(stopped["running"] or stopped["other_foreground"])
        self.assertIsNone(stopped["session"])

    def test_01_screen_and_game_are_independent(self):
        path=self.fixture.state / "focus-test"
        idle=self.call("screen","status")
        self.assertTrue(idle["home_screen"])
        self.assertFalse(idle["running"])
        session=self.execute("game","launch",TITLE)["session"]
        try:
            game=self.call("screen","status")
            self.assertEqual((game["screen"],game["game_name"],game["game_focused"]),("game","测试样例",True))
            for focus, screen, home in (("NPXS40087","home",True),("NPXS40123","system",False),
                                         ("PPSA55555","other",False),("unknown","unknown",None)):
                path.write_text(focus,encoding="utf-8")
                value=self.call("screen","status")
                self.assertEqual((value["session"],value["screen"],value["home_screen"]),(session,screen,home))
                self.assertTrue(value["running"])
                self.assertIs(value["game_focused"],None if home is None else False)
                check=self.call("check")
                self.assertTrue(check["game_running"])
                self.assertEqual(check["screen"],screen)
                self.assertNotIn(TITLE,json.dumps(check))
        finally:
            path.unlink(missing_ok=True)
            self.execute("game","close",TITLE,"--session",str(session))

    def test_02_package_lifecycle(self):
        f = self.fixture
        file = f.base / "package.pkg"
        file.write_bytes(GAME)
        args = ["game", "install", NEW, "--wait", "3"]
        self.assertEqual(self.call(*args, code=5)["code"], "mismatch")
        self.execute("file", "put", NEW + ".pkg", file)
        f.storage_busy = True
        busy = self.call("game", "job")
        self.assertTrue(busy["active"])
        self.assertEqual(busy["progress"], 37.25)
        self.call(*args, code=4)
        f.storage_busy = False
        installed = self.execute(*args)
        self.assertTrue(installed["verified"])
        self.assertEqual(self.call(*args)["action"], "unchanged")
        f.games[-1]["mounted"] = True
        self.rejected("package/uninstall", {"title": NEW}, "protected")
        f.games[-1]["mounted"] = False
        self.assertTrue(self.execute("game", "uninstall", NEW)["verified"])
        self.assertTrue((f.state / "files" / (NEW + ".pkg")).exists())
        self.assertEqual(self.call("game", "uninstall", NEW)["action"], "unchanged")
        self.assertEqual(len(f.games), 1)
        self.assertEqual(f.operations.count("/api/v1/packages/install"), 1)
        self.assertEqual(f.operations.count("/api/v1/games/uninstall"), 1)

    def test_03_apps_and_order(self):
        self.assertEqual(self.call("payload","list")["order"], BASE_ORDER.split(","))
        self.rejected("payload/install", {"module": "unregistered"}, "catalog")
        self.rejected("payload/move", {"module":"system","before":"web-file-mgr"}, "input")
        for app in ("pslinkclock", "pslinkspace"):
            for action in ("install", "launch", "enable"):
                self.assertTrue(self.execute("payload", action, app)["verified"])
        order = self.execute("payload","enable","pslinkspace","--before","pslinkclock")
        self.assertEqual(order["order"][-2:], ["local/pslinkspace","local/pslinkclock"])
        for app in ("pslinkclock", "pslinkspace"):
            extra = self.fixture.modules / app / "user-file"
            extra.write_bytes(b"untouched")
            self.rejected("payload/uninstall", {"module":app}, "protected")
            self.assertEqual(extra.read_bytes(),b"untouched")
            self.assertIn("local/" + app,self.fixture.order.split(","))
            extra.unlink()
            removed = self.execute("payload", "uninstall", app)
            self.assertTrue(removed["verified"] and removed["autostart_removed"] and removed["order_backup"])
        self.assertEqual(self.fixture.order, BASE_ORDER)
        self.assertEqual(self.fixture.slots, {})

    def test_03b_preserve_order_and_delay(self):
        f = self.fixture
        old = "local/system,local/web-file-mgr,!200,local/pslink,local/hearbridge"
        f.order, f.enabled = old, False
        try:
            self.rejected("payload/move", {"module": "pslink", "before": "web-file-mgr"}, "protected")
            args = ("payload", "move", "hearbridge", "--before", "pslink")
            self.rejected("payload/move",{"module":"hearbridge","before":"pslink","ticket":"old"},"input")
            self.assertEqual(f.order,old)
            f.reject_order = True
            failed = self.execute(*args, result=7)
            self.assertEqual(failed["code"], "uncertain")
            snapshot = f.state / "orders" / (failed["backup"] + ".json")
            self.assertEqual(json.loads(snapshot.read_text(encoding="utf-8"))["before"], old.split(","))
            self.assertEqual(f.order, old)
            f.reject_order = False
            result = self.execute(*args)
            self.assertFalse(result["enabled"])
            self.assertEqual(result["order"][:3], old.split(",")[:3])
            self.assertEqual(result["order"][3:], ["local/hearbridge", "local/pslink"])
            self.assertEqual(self.execute("payload", "move", "pslink", "--before", "hearbridge")["order"],
                             old.split(","))
        finally:
            f.order, f.enabled, f.reject_order = BASE_ORDER, True, False

    def test_03c_incomplete_library(self):
        f = self.fixture
        operations = len(f.operations)
        f.installed_count_delta = 1
        try:
            self.rejected("game/list", {}, "library")
            self.rejected("game/launch", {"title": TITLE}, "library")
            self.rejected("package/install", {"title": NEW}, "library")
            self.rejected("package/uninstall", {"title": TITLE}, "library")
            self.assertNotIn("/api/v1/games/uninstall", f.operations[operations:])
            self.assertNotIn("/api/v1/packages/install", f.operations[operations:])
        finally:
            f.installed_count_delta = 0

    def test_04_save_backup_restore(self):
        f = self.fixture
        live = f.save / "sdimg_main"
        profile = self.call("save", "list")["saves"][0]["profile"]
        self.assertEqual(len(profile), 12)
        self.assertNotEqual(profile, f.save.parents[1].name)
        backup = self.execute("save", "backup", TITLE, "--profile", profile)["manifest"]
        key = backup["snapshot"]
        self.assertTrue(self.call("save", "verify", key)["verified"])
        self.assertEqual(self.call("save", "restore", key)["action"], "unchanged")
        live.write_bytes(b"different length")
        self.rejected("save/restore", {"snapshot": key}, "layout")
        live.write_bytes(UPDATED)
        self.rejected("save/restore",{"snapshot":key,"preview":True},"input")
        self.assertEqual(live.read_bytes(),UPDATED)
        fail = f.state / "simulate-failure"
        fail.touch()
        try:
            error = self.execute("save", "restore", key, result=6)
            self.assertEqual(error["code"], "rolled_back")
            self.assertEqual(live.read_bytes(), UPDATED)
        finally:
            fail.unlink()
        self.assertFalse(self.call("save", "pending")["pending"])
        restored = self.execute("save", "restore", key)
        self.assertEqual(live.read_bytes(), INITIAL)
        self.assertEqual(restored["sha256"], backup["sha256"])
        prior = restored["safety_snapshot"]
        self.assertEqual((f.state / "saves" / prior / "sdimg_main").read_bytes(), UPDATED)
        self.assertGreaterEqual(len(self.call("save", "backups")["backups"]), 3)
        (f.state / "saves" / prior / "sdimg_main").write_bytes(b"bad")
        self.rejected("save/verify", {"snapshot": prior}, "mismatch")
        self.rejected("save/restore", {"snapshot": prior}, "mismatch")
        self.assertEqual(live.read_bytes(), INITIAL)

    def test_05_save_recovery(self):
        f = self.fixture
        live = f.save / "sdimg_main"
        key = self.execute("save", "backup", TITLE)["manifest"]["snapshot"]
        journal = f.state / "saves" / "pending.json"
        journal.write_bytes((f.state / "saves" / (key+".json")).read_bytes())
        live.write_bytes(UPDATED)
        self.assertTrue(self.call("save", "pending")["pending"])
        self.rejected("game/launch", {"title": TITLE}, "conflict")
        self.rejected("package/install", {"title": NEW}, "conflict")
        self.rejected("package/uninstall", {"title": TITLE}, "conflict")
        self.rejected("payload/launch", {"module": "pslinkclock"}, "conflict")
        self.rejected("save/backup", {"title": TITLE}, "conflict")
        self.rejected("save/restore", {"snapshot": key}, "conflict")
        self.rejected("save/recover", {"snapshot": "a"*32}, "conflict")
        self.assertTrue(self.execute("save", "recover")["verified"])
        self.rejected("save/recover", {}, "conflict")
        self.assertFalse(journal.exists())
        self.assertEqual(live.read_bytes(), INITIAL)

    def test_05b_invalid_protection(self):
        f = self.fixture
        live = f.save / "sdimg_main"
        before = live.read_bytes()
        manifest = self.execute("save", "backup", TITLE)["manifest"]
        key = manifest["snapshot"]
        journal = f.state / "saves" / "pending.json"
        try:
            for content in [b"not-json", b"{}", json.dumps({**manifest, "title": NEW}).encode(),
                            json.dumps({**manifest, "extra": "private"}).encode()]:
                journal.write_bytes(content)
                pending = self.call("save", "pending")
                self.assertTrue(pending["pending"] and pending["invalid_record"])
                self.assertTrue(self.call("check", code=4)["invalid_record"])
                self.assertNotIn("safety", pending)
                self.rejected("save/recover", {"snapshot": key}, "conflict")
                self.rejected("game/launch", {"title": TITLE}, "conflict")
                self.assertEqual(live.read_bytes(), before)
                self.assertEqual(journal.read_bytes(), content)
        finally:
            journal.unlink(missing_ok=True)
        index = journal.parent / (key + ".json")
        original = index.read_bytes()
        try:
            index.write_text(json.dumps({**manifest, "extra": "private"}), encoding="utf-8")
            self.rejected("save/verify", {"snapshot": key}, "snapshot")
            self.assertNotIn(key, [x["snapshot"] for x in self.call("save", "backups")["backups"]])
        finally:
            index.write_bytes(original)

    def test_05d_metadata_binding(self):
        f = self.fixture
        live = f.save / "sdimg_main"
        manifest = self.execute("save", "backup", TITLE)["manifest"]
        key = manifest["snapshot"]
        self.assertEqual(manifest["format"], 2)
        self.assertEqual(len(manifest["manifest_sha256"]), 64)
        index = f.state / "saves" / (key + ".json")
        before = index.read_bytes()
        original = live.read_bytes()
        try:
            for field, value in (("title", NEW), ("profile", "0"*12), ("created", manifest["created"] + 1),
                                 ("files", 7), ("bytes", 12), ("sha256", "d" * 64), ("manifest_sha256", "0"*64)):
                index.write_text(json.dumps({**manifest, field: value}), encoding="utf-8")
                self.rejected("save/verify", {"snapshot": key}, "snapshot")
                self.rejected("save/restore", {"snapshot": key}, "snapshot")
                self.assertEqual(live.read_bytes(), original)
        finally:
            index.write_bytes(before)
        self.assertTrue(self.call("save", "verify", key)["verified"])

    def test_05c_multiple_profiles(self):
        f = self.fixture
        second = f.save.parents[2] / "11223344" / "savedata_prospero" / TITLE
        second.mkdir(parents=True)
        live = second / "sdimg_main"
        live.write_bytes(INITIAL)
        self.addCleanup(live.unlink)
        profiles = self.call("save", "list", "--title", TITLE)["saves"]
        self.assertEqual(len(profiles), 2)
        self.rejected("save/backup", {"title": TITLE}, "conflict")
        tag = hashlib.sha256(b"11223344").hexdigest()[:12]
        result = self.execute("save", "backup", TITLE, "--profile", tag)
        self.assertEqual(result["manifest"]["profile"], tag)
        self.assertEqual(live.read_bytes(), INITIAL)

    def test_06_files(self):
        f = self.fixture
        for name, data in [("空文件.txt", b""), ("空 格+1.bin", os.urandom(600001))]:
            src = f.base / name
            dst = f.base / ("copy-" + name)
            src.write_bytes(data)
            self.assertTrue(self.execute("file","put",name,src)["verified"])
            self.assertTrue(self.call("file","verify",name,src)["verified"])
            self.assertTrue(self.call("file","get",name,dst)["verified"])
            self.assertEqual(dst.read_bytes(),data)
            self.call("file","get",name,dst,code=2)
            self.call("file","put",name,src,code=4)
        entries = {item["name"] for item in self.call("file", "list")["files"]}
        self.assertTrue({"空文件.txt", "空 格+1.bin"}.issubset(entries))
        self.rejected("file/info",{"name":"../peers.txt"},"input")

    def test_06a_live_logs(self):
        root = self.fixture.base / "data/homebrew" / TITLE / "logs"
        root.mkdir(parents=True)
        log = root / "start.log"
        log.write_bytes(b"a" * 300000 + "\r\n开始\r\n第二行\n".encode())
        (root / "empty.log").touch()
        self.call("game", "logs", code=2)
        running = self.execute("game", "launch", TITLE)
        try:
            files = self.call("game", "logs")["files"]
            self.assertEqual({f["name"] for f in files}, {"start.log", "empty.log"})
            self.assertEqual(self.call("game", "log", "empty.log")["lines"], [])
            read = self.call("game", "log", "start.log", "--lines", "2")
            self.assertEqual(read["lines"], ["开始", "第二行"])
            self.assertTrue(read["truncated"])
            self.assertEqual(read["bytes"] - read["offset"], 262144)
            with log.open("ab") as stream:
                stream.write(b"third\n")
            self.assertEqual(self.call("file", "tail", read["name"], "--lines", "1")["lines"], ["third"])
            self.call("file", "tail", read["name"], "--lines", "0", code=2)
            self.assertEqual(self.call("game", "status")["session"], running["session"])
        finally:
            self.execute("game", "close", TITLE, "--session", str(running["session"]))

    def test_06b_external_data(self):
        base = self.fixture.base
        path = f"/data/games/{NEW}"
        root = base / path[1:]
        (root / "data/options").mkdir(parents=True)
        src = base / "sample.txt"
        src.write_bytes(b"alpha")
        first = self.execute("file", "put", path + "/settings.ini", src)
        listing = self.call("game", "data", "--title", NEW)["roots"][0]
        self.assertEqual(listing["directories"], ["data"])
        self.assertEqual(listing["directory_status"]["data"], {"listed": True, "files": 0, "directories": 1,
                                                              "mode": format((root/"data").stat().st_mode & 0o777, "04o")})
        self.assertEqual(self.call("file", "info", first["name"])["sha256"], first["sha256"])
        self.call("file", "put", first["name"], src, "--new-only", code=4)
        src.write_bytes(b"beta")
        self.call("file", "put", first["name"], src, "--replace", "f"*64, code=4)
        replaced = self.execute("file", "put", first["name"], src, "--replace", first["sha256"])
        self.assertEqual((root/"settings.ini").read_bytes(), b"beta")
        self.assertEqual(self.call("file", "info", replaced["backup"])["sha256"], first["sha256"])
        name = path + "/data/options/样本.dat"
        self.execute("file", "put", name, src)
        self.call("file", "verify", name, src)
        self.call("file", "get", name, base/"copy.dat")
        self.assertEqual((base/"copy.dat").read_bytes(), b"beta")
        self.call("file", "put", "sample.txt", src, "--replace", first["sha256"], code=2)

    def test_06c_boundaries(self):
        path = f"/data/{TITLE}"
        root = self.fixture.base / path[1:]
        (root / "config").mkdir(parents=True)
        (root / "sce_sys").mkdir()
        (root / "config/sub").symlink_to(root/"sce_sys", target_is_directory=True)
        (root / "config/link.txt").symlink_to(self.fixture.state/"peers.txt")
        (root / "config/.foo.ini").write_bytes(b"fixture")
        self.assertEqual(self.call("file", "list", path + "/config")["files"], [{"name": ".foo.ini","bytes": 7}])
        for name in ("../peers.txt", "config/sub/test.ini", "config/link.txt", "config//test.ini",
                     "config/./test.ini", "config/../test.ini"):
            self.rejected("file/info", {"name": path + "/" + name}, "input")
        for name in ("/user", "/data/ps5-link", "/data/pldmgr", path + "/config/sub"):
            self.rejected("file/list", {"path": name}, "input")
        self.rejected("file/begin", {"name": path + "/config/sub/new.ini", "sha256": "a"*64, "bytes": 0}, "input")

    def test_06d_stale_replace(self):
        path = f"/data/homebrew/{NEW}/test.ini"
        target = self.fixture.base / path[1:]
        target.parent.mkdir(parents=True)
        target.write_bytes(b"old")
        body = {"name": path, "bytes": 0, "sha256": hashlib.sha256(b"").hexdigest(),
                "previous": hashlib.sha256(b"old").hexdigest()}
        upload = self.client.call("file/begin",body)["upload"]
        target.write_bytes(b"changed")
        self.rejected("file/commit", {"upload": upload}, "conflict")
        self.assertEqual(target.read_bytes(), b"changed")

    def test_06e_permissions(self):
        path = f"/data/homebrew/{TITLE}/config"
        folder = self.fixture.base / path[1:]
        folder.mkdir(parents=True, exist_ok=True)
        target = folder / "mode.ini"
        target.write_bytes(b"fixture\n")
        folder.chmod(0o700)
        target.chmod(0o600)
        name = path + "/mode.ini"
        self.assertEqual(self.call("file", "stat", name)["mode"], "0600")
        result = self.call("file","chmod",path,"755")
        self.assertEqual(result["before"],"0700")
        self.assertFalse(result["recursive"])
        self.assertTrue(result["verified"])
        self.assertEqual(result["mode"], "0755")
        self.assertEqual(self.call("file", "stat", name)["mode"], "0600")
        self.assertEqual(self.call("file", "chmod", path, "0755")["action"], "unchanged")
        self.assertTrue(self.execute("file", "chmod", name, "0644")["verified"])
        self.assertEqual(target.stat().st_mode & 0o777, 0o644)
        self.assertEqual(target.read_bytes(), b"fixture\n")
        self.assertEqual(self.execute("file", "chmod", name, "0600")["mode"], "0600")
        self.assertEqual(self.execute("file", "chmod", path, "0700")["mode"], "0700")

    def test_06f_permissions_reject(self):
        path = f"/data/games/{TITLE}/data"
        folder = self.fixture.base / path[1:]
        folder.mkdir(parents=True, exist_ok=True)
        target = folder / "test.txt"
        target.write_bytes(b"demo")
        target.chmod(0o600)
        name = path + "/test.txt"
        for mode in ("777", 755, "4755", "0888", "0x40", "06440", ""):
            self.rejected("file/chmod", {"name": name, "mode": mode}, "input")
        self.rejected("file/chmod", {"name": name, "mode": "0700", "recursive": True}, "input")
        (folder / "link.txt").symlink_to(target)
        for denied in (path + "/link.txt", path.rsplit("/", 2)[0], path + "/../data", "/user", "/data/ps5-link"):
            self.rejected("file/chmod", {"name": denied, "mode": "0700"}, "input")
        args = ["file", "chmod", name, "0644"]
        target.rename(folder / "old.txt")
        target.write_bytes(b"demo")
        target.chmod(0o600)
        self.rejected("file/chmod",{"name":name,"mode":"0644","preview":True},"input")
        self.assertEqual(target.stat().st_mode & 0o777, 0o600)
        os.link(target, folder / "other.txt")
        self.rejected("file/chmod", {"name": name, "mode": "0644"}, "input")

    def test_06g_game_tree(self):
        path = f"/data/homebrew/{NEW}"
        root = self.fixture.base / path[1:]
        root.mkdir(exist_ok=True, parents=True)
        (root/"new folder").mkdir()
        src = self.fixture.base / "arbitrary.sample"
        src.write_bytes(b"data")
        for leaf in ("new folder/无后缀", "new folder/.hidden", "new folder/any.custom", "sample%1.bin"):
            self.assertTrue(self.execute("file", "put", path+"/"+leaf, src)["verified"])
            self.assertEqual((root/leaf).read_bytes(), b"data")
        self.assertEqual(len(self.call("file","list",path+"/new folder")["files"]), 3)

    def test_06h_offline_update(self):
        path = f"/data/homebrew/{TITLE}/eboot.bin"
        target = self.fixture.base / path[1:]
        target.parent.mkdir(parents=True,exist_ok=True)
        target.write_bytes(b"old simulated file")
        target.chmod(0o755)
        original = self.call("file","info",path)["sha256"]
        src = self.fixture.base / "new.sample"
        src.write_bytes(b"simulated update")
        self.call("file","put",path,src,code=4)
        args = ("file","put",path,src,"--replace",original)
        result = self.execute(*args)
        self.assertTrue(result["verified"])
        self.assertEqual(target.read_bytes(),src.read_bytes())
        self.assertEqual(target.stat().st_mode & 0o777,0o755)
        bak = self.fixture.base / "old.sample"
        self.call("file","get",result["backup"],bak)
        self.assertEqual(self.execute("file","put",path,bak,"--replace",result["sha256"])["sha256"],original)
        raw = {"name":path,"previous":original,"bytes":src.stat().st_size,"sha256":result["sha256"]}
        upload = self.client.call("file/begin", raw)["upload"]
        self.client.call("file/part",{"upload":upload,"offset":0,"data":src.read_bytes().hex()})
        running = self.execute("game","launch",TITLE)
        try:
            self.rejected("file/commit", {"upload":upload}, "busy")
            self.assertEqual(self.call(*args,code=4)["code"],"busy")
            self.assertEqual(self.call("file","info",path)["sha256"],original)
        finally:
            self.execute("game","close",TITLE,"--session",str(running["session"]))

    def test_06i_recursive_permissions(self):
        path = f"/data/homebrew/{TITLE}/permission sample"
        top = self.fixture.base / path[1:]
        sub = top / "nested"
        sub.mkdir(parents=True)
        entries = [top/".hidden", sub/"x.bin", sub/"无后缀"]
        for file in entries:
            file.write_bytes(b"sample")
            file.chmod(0o600)
        for folder in (top, sub):
            folder.chmod(0o700)
        args = ["file", "chmod", path, "755", "-R", "--file-mode", "644"]
        self.assertTrue(all((file.stat().st_mode & 0o777)==0o600 for file in entries))
        result = self.execute(*args)
        self.assertTrue(result["verified"] and result["recursive"])
        self.assertEqual((result["directories"],result["files"],result["changes"]),(2,3,5))
        self.assertEqual(result["adds_file_execute"],0)
        self.assertEqual(self.call(*args)["action"],"unchanged")
        self.assertTrue(all((d.stat().st_mode & 0o777)==0o755 for d in (top,sub)))
        self.assertTrue(all((file.stat().st_mode & 0o777)==0o644 for file in entries))
        uniform = ["file","chmod",path,"0755","--recursive"]
        changed = self.call(*uniform)
        self.assertEqual((changed["adds_file_execute"],changed["changes"]),(3,3))
        self.assertTrue(all((file.stat().st_mode & 0o777)==0o755 for file in entries))
        self.execute("file","chmod",path,"700","-R","--file-mode","600")
        self.assertTrue(all((file.stat().st_mode & 0o777)==0o600 for file in entries))

    def test_06j_recursive_boundaries(self):
        path = f"/data/homebrew/{TITLE}/batch"
        top = self.fixture.base / path[1:]
        top.mkdir(parents=True)
        top.chmod(0o700)
        args = ["file","chmod",path,"0755","--recursive"]
        (top/"sub").symlink_to(self.fixture.state,target_is_directory=True)
        self.call(*args,code=2)
        self.call("file","chmod",path,"755","--file-mode","644",code=2)
        self.assertEqual(top.stat().st_mode & 0o777,0o700)
        (top/"sub").unlink()
        (top/"f").write_bytes(b"file")
        os.link(top/"f", top/"link")
        self.call(*args,code=2)
        (top/"link").unlink()
        (top/"f").chmod(0o4600)
        self.call(*args,code=2)
        self.assertEqual(top.stat().st_mode & 0o777,0o700)
        (top/"f").chmod(0o600)
        for i in range(2047):
            (top/str(i)).touch()
        result = self.call(*args)
        self.assertEqual((result["files"], result["directories"]), (2048,1))
        self.assertEqual(top.stat().st_mode & 0o777,0o755)
        self.assertEqual((top/"2046").stat().st_mode & 0o777,0o755)

    def test_06k_move_and_delete(self):
        name = "transfer034.txt"
        src = self.fixture.base / name
        src.write_bytes(b"move test")
        self.execute("file", "put", name, src)
        path = f"/data/games/{TITLE}/move-test"
        folder = self.fixture.base / path[1:]
        folder.mkdir(parents=True)
        dest = path + "/临时文件"
        args = ["file", "move", name, dest]
        self.assertFalse((folder/"临时文件").exists())
        self.call("file","verify",name,src)
        (folder/"临时文件").write_bytes(b"other")
        self.call(*args,code=4)
        self.assertEqual((folder/"临时文件").read_bytes(), b"other")
        (folder/"临时文件").unlink()
        self.assertTrue(self.execute(*args)["verified"])
        self.assertFalse((self.fixture.state/"files"/name).exists())
        self.call("file","verify",dest,src)
        self.execute("file","move",dest,path+"/renamed")
        self.execute("file","move",path+"/renamed",name)
        self.call("file","verify",name,src)
        delete = ["file","delete",name]
        result = self.call(*delete)
        self.assertEqual(result["bytes"],src.stat().st_size)
        self.assertTrue(result["permanent"] and result["verified"])
        self.assertEqual(result["removed"],1)
        self.assertNotIn("confirm",result)
        self.assertNotIn("plan",result)
        self.assertFalse((self.fixture.state/"files"/name).exists())
        self.call(*delete,code=2)
        self.assertEqual(self.call("file","delete",path)["directories"],1)
        self.assertFalse(folder.exists())

    def test_06l_recursive_delete_and_move(self):
        path = f"/data/homebrew/{NEW}/tree"
        folder = self.fixture.base / path[1:]
        (folder / "a").mkdir(parents=True)
        (folder / "a/.test").write_bytes(b"nested")
        (folder / "b").write_bytes(b"single")
        self.call("file","delete",path,code=4)
        self.call("file","move",path,path+"/a/x",code=2)
        self.call("file","move",path,"workspace",code=2)
        new = path + "-moved"
        reply = self.execute("file","move",path,new)
        self.assertEqual(reply["moved"],4)
        self.assertFalse(folder.exists())
        target = self.fixture.base / new[1:]
        self.assertEqual((target/"a/.test").read_bytes(),b"nested")
        args = ["file","delete",new,"--recursive"]
        result = self.call(*args)
        self.assertEqual((result["files"],result["directories"],result["bytes"]),(2,2,12))
        self.assertEqual(result["removed"],4)
        self.assertTrue(result["recursive"] and result["verified"])
        self.assertNotIn("confirm",result)
        self.assertFalse(target.exists())

    def test_06m_delete_boundaries(self):
        for root in (f"/data/{TITLE}",f"/data/homebrew/{TITLE}",f"/data/games/{TITLE}"):
            (self.fixture.base / root[1:]).mkdir(parents=True,exist_ok=True)
            self.rejected("file/delete",{"path":root,"recursive":True},"input")
            self.rejected("file/move",{"name":root,"destination":root+"/x"},"input")
        path = f"/data/{TITLE}/keep"
        base = self.fixture.base / path[1:]
        base.mkdir()
        src = base / "item"
        src.write_bytes(b"safe")
        (base / "ref").symlink_to(self.fixture.state, target_is_directory=True)
        for leaf in ("", ".", "..", "../peers.txt", "/data", "/user", path+"/ref",
                     path+"/ref/peers.txt", path+"/../keep/item", path+"//item"):
            self.rejected("file/delete",{"path":leaf},"input")
        self.rejected("file/delete",{"path":path,"recursive":True},"input")
        self.rejected("file/delete",{"path":path,"recursive":"true"},"input")
        self.rejected("file/delete",{"path":path+"/item","recursive":True},"input")
        self.rejected("file/move",{"name":path, "destination":path+"-x"},"input")
        for dest in ("/data/ps5-link/x",path+"/ref/x",path+"/no-parent-missing/x",path+"/item"):
            self.rejected("file/move",{"name":path+"/item","destination":dest},"input")
        self.assertEqual(src.read_bytes(),b"safe")
        (base/"ref").unlink()
        os.link(src,base/"hard")
        self.rejected("file/delete",{"path":path,"recursive":True},"input")

    def test_06n_resume_target_started(self):
        name = f"/data/homebrew/{TITLE}/resume/eboot.bin"
        program = self.fixture.base / name[1:]
        program.parent.mkdir(parents=True)
        program.write_bytes(b"original")
        raw = dict(name=name, previous=hashlib.sha256(b"original").hexdigest(),
                   bytes=6, sha256=hashlib.sha256(b"update").hexdigest())
        token = self.client.call("file/begin", raw)["upload"]
        self.client.call("file/part", dict(upload=token, offset=0, data=b"up".hex()))
        running = self.execute("game", "launch", TITLE)
        try:
            self.rejected("file/begin", raw, "busy")
            self.assertFalse(self.call("file", "upload-status")["active"])
            self.assertEqual(program.read_bytes(), b"original")
        finally:
            self.execute("game", "close", TITLE, "--session", str(running["session"]))

    def test_06n_other_program(self):
        base = self.fixture.base
        path = "/data/homebrew/CUSA81651/batch"
        dest = f"/data/homebrew/{TITLE}/incoming"
        folder = base / path[1:]
        folder.mkdir(parents=True)
        (base / dest[1:]).mkdir(parents=True)
        program = path + "/eboot.bin"
        (folder / "eboot.bin").write_bytes(b"old")
        src = base / "other.sample"
        src.write_bytes(b"new")
        running = self.execute("game", "launch", TITLE)
        try:
            self.assertTrue(self.call("file", "put", program, src, "--replace", "--mode", "0755")["verified"])
            self.assertEqual((folder / "eboot.bin").read_bytes(), b"new")
            self.call("file", "chmod", path, "0700", "-R")
            self.rejected("file/move", {"name":program, "destination":dest+"/eboot.bin"}, "busy")
            self.rejected("file/move", {"name":path, "destination":dest+"/batch"}, "busy")
            self.call("file", "move", program, path+"/other")
            self.call("file", "move", path+"/other", program)
            self.call("file", "move", path, path+"2")
            self.call("file", "delete", path+"2", "-R")
            self.assertEqual(self.call("game", "status")["session"], running["session"])
        finally:
            self.execute("game", "close", TITLE, "--session", str(running["session"]))

    def test_06n_build_target(self):
        base = self.fixture.base
        other = "PPSA81651"
        folder = base / "data/homebrew" / other
        folder.mkdir(parents=True)
        program = folder / "eboot.bin"
        program.write_bytes(b"old")
        (base / "p.sample").write_bytes(b"new")
        (base / "c.sample").write_bytes(b"config")
        man = base / "target.json"
        def emit(title):
            man.write_text(json.dumps(dict(title=title, label="other", root="homebrew", files=[
                dict(local="p.sample", path="eboot.bin", mode="0755"),
                dict(local="c.sample", path="other.ini")])), encoding="utf-8")
        running = self.execute("game", "launch", TITLE)
        try:
            emit(other)
            snap = self.call("build", "switch", man)["snapshot"]
            self.assertEqual(program.read_bytes(), b"new")
            self.assertTrue(self.call("build", "rollback", snap)["verified"])
            self.assertEqual(program.read_bytes(), b"old")
            self.assertTrue(self.call("build", "use", snap)["verified"])
            self.assertTrue(self.call("build", "verify", snap)["verified"])
            emit(TITLE)
            active = folder.parent / TITLE / "eboot.bin"
            active.parent.mkdir(exist_ok=True)
            if not active.exists():
                active.write_bytes(b"active")
            original = active.read_bytes()
            self.assertEqual(self.call("build", "switch", man, code=4)["code"], "busy")
            self.assertEqual(active.read_bytes(), original)
            self.assertFalse((active.parent / "other.ini").exists())
            self.assertEqual(self.call("game", "status")["session"], running["session"])
        finally:
            self.execute("game", "close", TITLE, "--session", str(running["session"]))

    def test_06n_program_metadata(self):
        import struct
        name = "/data/custom title/eboot.bin"
        program = self.fixture.base / name[1:]
        meta = program.parent / "sce_sys"
        meta.mkdir(parents=True)
        program.write_bytes(b"mock")
        running = self.execute("game", "launch", TITLE)
        try:
            args = ("file", "chmod", name, "0755")
            program.chmod(0o644)
            self.assertEqual(self.call(*args, code=4)["code"], "busy")
            param = meta / "param.json"
            param.write_text(json.dumps({"titleId":TITLE}), encoding="utf-8")
            self.assertEqual(self.call(*args, code=4)["code"], "busy")
            param.write_text(json.dumps({"titleId":"PPSA81652"}), encoding="utf-8")
            self.call(*args)
            param.unlink()
            sfo = struct.pack("<4sIIIIHHIII", b"\0PSF", 257, 36, 48, 1, 0, 0x204, 10, 10, 0)
            (meta / "param.sfo").write_bytes(sfo + b"TITLE_ID\0\0\0\0" + NEW.encode() + b"\0")
            self.call("file", "chmod", name, "0644")
            self.call("file", "move", "/data/custom title", "/data/renamed title")
            self.call("file", "delete", "/data/renamed title", "-R")
            self.assertFalse((self.fixture.base / "data/renamed title").exists())
        finally:
            self.execute("game", "close", TITLE, "--session", str(running["session"]))

    def test_06n_game_program_and_legacy_delete(self):
        path = f"/data/games/{TITLE}/samples"
        base = self.fixture.base / path[1:]
        base.mkdir(parents=True)
        (base/"eboot.bin").write_bytes(b"mock")
        (base/"other").write_bytes(b"mock2")
        running = self.execute("game","launch",TITLE)
        try:
            self.rejected("file/delete",{"path":path,"recursive":True},"busy")
            self.rejected("file/move",{"name":path+"/eboot.bin","destination":path+"/x"},"busy")
        finally:
            self.execute("game","close",TITLE,"--session",str(running["session"]))
        name = path+"/other"
        for body in ({"name":name,"recursive":False}, {"name":name,"ticket":"a"*32},
                     {"path":name,"ticket":"b"*32}, {"path":name,"preview":True},
                     {"path":name,"recursive":False,"destination":"sample"}):
            self.rejected("file/delete",body,"input")
        self.assertTrue((base/"eboot.bin").exists())
        self.assertTrue((base/"other").exists())

    def test_07_file_conflict(self):
        raw = {"name":"protected.txt","bytes":3,"sha256":hashlib.sha256(b"abc").hexdigest()}
        upload = self.client.call("file/begin",raw)["upload"]
        self.client.call("file/part",{"upload":upload,"offset":0,"data":"616263"})
        dest = self.fixture.state/"files"/"protected.txt"
        dest.write_text("changed",encoding="utf-8")
        self.rejected("file/commit",{"upload":upload},"io")
        self.assertEqual(dest.read_text(encoding="utf-8"),"changed")
        dest.unlink()
        self.rejected("file/commit",{"upload":upload},"conflict")

    def test_07a_exclusive_copy(self):
        path = self.fixture.base / "no-link.bin"
        path.write_bytes(b"copy-test" * 45000)
        result = self.execute("file", "put", path.name, path)
        self.assertEqual(result["publish"], "exclusive_copy")
        self.assertEqual((self.fixture.state / "files" / path.name).read_bytes(), path.read_bytes())

    def test_07_resume(self):
        src = self.fixture.base / "resume.src"
        data = os.urandom(535421)
        src.write_bytes(data)
        raw = {"name": "resume.bin", "bytes": len(data), "sha256": hashlib.sha256(data).hexdigest(),
               "mode": "0640"}
        token = self.client.call("file/begin",raw)["upload"]
        self.client.call("file/part",{"upload":token,"offset":0,"data":data[:12345].hex()})
        state = self.call("file","upload-status")
        self.assertEqual(state["offset"],12345)
        self.assertNotIn("upload",state)
        self.assertNotIn("task",state)
        for key, value in (("mode","0600"),("name","other"),("sha256","0"*64),("bytes",123)):
            self.rejected("file/begin",{**raw,key:value},"busy")
        self.call("file","cancel","wrong",code=4)
        resumed = self.call("file","put",raw["name"],src,"--mode","640")
        self.assertEqual(resumed["resumed_bytes"],12345)
        self.assertEqual((self.fixture.state/"files"/raw["name"]).read_bytes(),data)
        self.assertFalse(self.call("file","upload-status")["active"])

    def test_07_cancel_and_stale(self):
        raw = {"name":"cancel.bin","bytes":3,"sha256":hashlib.sha256(b"abc").hexdigest()}
        token = self.client.call("file/begin",raw)["upload"]
        status = self.client.call("file/upload-status")
        cancel = {k:status[k] for k in ("name","task","offset")}
        self.client.call("file/part",{"upload":token,"offset":0,"data":"61"})
        self.rejected("file/cancel",cancel,"conflict")
        new = self.client.call("file/begin",raw)
        self.assertNotEqual(new["upload"],token)
        self.rejected("file/cancel",{"upload":token},"conflict")
        self.assertEqual(self.call("file","cancel","cancel.bin")["action"],"file/cancel")
        self.assertFalse(self.call("file","upload-status")["active"])
        self.assertFalse(list((self.fixture.state/"files").glob(".part-*")))

    def test_07_prefix_corrupt(self):
        src = self.fixture.base/"bad-prefix"
        src.write_bytes(b"abc")
        raw = {"name":"corrupt.bin","bytes":3,"sha256":hashlib.sha256(b"abc").hexdigest()}
        token = self.client.call("file/begin",raw)["upload"]
        self.client.call("file/part",{"upload":token,"offset":0,"data":"ff"})
        with self.assertRaises(Failure) as exc:
            self.client.push(src,raw["name"])
        self.assertEqual(exc.exception.data["code"],"mismatch")
        self.assertFalse(self.call("file","upload-status")["active"])
        self.assertFalse((self.fixture.state/"files"/raw["name"]).exists())

    def test_07_lost_receipt(self):
        src = self.fixture.base/"lost"
        src.write_bytes(os.urandom(300000))
        send = self.client.call
        for accepted in (True, False):
            seen = []
            def drop_first(route, body=None):
                if route == "file/part" and not seen:
                    seen.append(body["offset"])
                    if accepted:
                        send(route,body)
                    raise Failure("uncertain","模拟断线")
                return send(route,body)
            with patch.object(self.client,"call",side_effect=drop_first):
                result = self.client.push(src,"lost-"+str(accepted))
            self.assertTrue(result["verified"])
            self.assertEqual(seen,[0])

    def test_07_log_snapshot(self):
        folder = self.fixture.base/"data/live-snapshot"
        folder.mkdir()
        source = folder/"run.log"
        name = "/data/live-snapshot/run.log"
        data = os.urandom(530743)
        send = self.client.call
        for mode in ("append","truncate","rotate","rewrite"):
            source.write_bytes(data)
            dest = self.fixture.base/("snapshot-"+mode)
            def mutate(route,body=None):
                result = send(route,body)
                if route == "file/read-log" and body["offset"] == 0:
                    if mode == "append":
                        with source.open("ab") as stream:
                            stream.write(b"new"*10000)
                    elif mode == "truncate":
                        source.write_bytes(b"x")
                    else:
                        if mode == "rotate":
                            source.rename(folder/"run.log.1")
                        source.write_bytes(b"X"*len(data))
                return result
            with patch.object(self.client,"call",side_effect=mutate):
                if mode == "append":
                    self.assertTrue(self.client.pull(name,dest,snapshot=True)["verified"])
                    self.assertEqual(dest.read_bytes(),data)
                else:
                    with self.assertRaises(Failure):
                        self.client.pull(name,dest,snapshot=True)
                    self.assertFalse(dest.exists())
        source.write_bytes(b"")
        dest = self.fixture.base/"empty-snapshot"
        self.assertTrue(self.call("file","get",name,dest,"--snapshot")["snapshot"])
        self.assertEqual(dest.read_bytes(),b"")

    def test_07b_incomplete_file(self):
        raw = {"name": "partial.bin", "bytes": 3, "sha256": hashlib.sha256(b"abc").hexdigest()}
        upload = self.client.call("file/begin", raw)["upload"]
        self.rejected("file/part", {"upload": upload, "offset": 1, "data": "ab"}, "conflict")
        self.rejected("file/commit", {"upload": upload}, "conflict")
        self.client.call("file/cancel", {"upload": upload})
        self.assertFalse((self.fixture.state / "files/partial.bin").exists())
        self.assertEqual(list((self.fixture.state / "files").glob(".part-*")), [])

    def test_07c_hash_changed(self):
        raw = {"name": "wrong.bin", "bytes": 3, "sha256": hashlib.sha256(b"abc").hexdigest()}
        upload = self.client.call("file/begin", raw)["upload"]
        self.client.call("file/part", {"upload": upload, "offset": 0, "data": "616264"})
        self.rejected("file/commit", {"upload": upload}, "mismatch")
        self.assertFalse((self.fixture.state / "files/wrong.bin").exists())
        self.assertEqual(list((self.fixture.state / "files").glob(".part-*")), [])

    def test_07d_insufficient_storage(self):
        f = self.fixture
        marker = f.state / "simulate-low-space"
        live = f.save / "sdimg_main"
        before = live.read_bytes()
        manifest = self.execute("save", "backup", TITLE)["manifest"]
        live.write_bytes(UPDATED)
        marker.touch()
        try:
            self.rejected("file/begin", {"name": "space.bin", "bytes": 4, "sha256": "f" * 64}, "space")
            self.rejected("package/install", {"title": NEW}, "space")
            self.assertEqual(self.execute("save", "restore", manifest["snapshot"], result=4)["code"], "conflict")
            self.assertEqual(live.read_bytes(), UPDATED)
            self.assertFalse((f.state / "saves/pending.json").exists())
            self.assertFalse((f.state / "files/space.bin").exists())
        finally:
            marker.unlink()
            live.write_bytes(before)

    def test_07e_upload_modes(self):
        src = self.fixture.base / "mode-upload.sample"
        src.write_bytes(b"sample" * 48000)
        default = self.execute("file","put","mode-default.bin",src)
        self.assertEqual(default["mode"], "0600")
        args = ["file","put","mode-workspace.bin",src,"--mode","755"]
        written = self.call(*args)
        self.assertEqual(written["mode"], "0755")
        self.assertEqual(self.call("file","stat",args[2])["mode"],"0755")
        self.assertEqual((self.fixture.state/"files"/args[2]).read_bytes(),src.read_bytes())
        src.write_bytes(b"")
        self.assertEqual(self.execute("file","put","mode-empty",src,"--mode","0000")["mode"],"0000")
        self.assertEqual(self.call("file","stat","mode-empty")["mode"],"0000")

    def test_07f_replace_modes(self):
        path=f"/data/homebrew/{NEW}/config/modes.ini"
        dest=self.fixture.base/path[1:]
        dest.parent.mkdir(parents=True,exist_ok=True)
        src=self.fixture.base/"mode-source.ini"
        src.write_bytes(b"first")
        initial=self.execute("file","put",path,src,"--mode","0644")
        self.assertEqual(dest.stat().st_mode & 0o777,0o644)
        src.write_bytes(b"next")
        inherited=self.execute("file","put",path,src,"--replace",initial["sha256"])
        self.assertEqual(inherited["mode"],"0644")
        self.assertEqual(dest.stat().st_mode & 0o777,0o644)
        src.write_bytes(b"final")
        args=["file","put",path,src,"--replace",inherited["sha256"],"--mode","0400"]
        dest.chmod(0o600)
        self.assertEqual(dest.read_bytes(),b"next")
        reply=self.execute(*args)
        self.assertEqual((reply["previous_mode"],reply["mode"]),("0600","0400"))
        self.assertEqual(dest.read_bytes(),b"final")
        self.assertEqual(dest.stat().st_mode & 0o777,0o400)
        self.assertEqual((self.fixture.state/"files"/reply["backup"]).read_bytes(),b"next")

    def test_07g_mode_input_and_race(self):
        raw={"name":"invalid-mode","sha256":hashlib.sha256(b"").hexdigest(),"bytes":0}
        for value in ("",None,644,"644","0800","4755","06444","-644","0o600",False):
            self.rejected("file/begin",{**raw,"mode":value},"input")
        path=f"/data/games/{TITLE}/mode-race.ini"
        target=self.fixture.base/path[1:]
        target.parent.mkdir(parents=True,exist_ok=True)
        target.write_bytes(b"keep")
        target.chmod(0o600)
        raw.update(name=path,previous=hashlib.sha256(b"keep").hexdigest(),mode="0644")
        upload = self.client.call("file/begin", raw)["upload"]
        target.chmod(0o640)
        self.rejected("file/commit",{"upload":upload},"conflict")
        self.assertEqual(target.read_bytes(),b"keep")
        self.assertEqual(target.stat().st_mode & 0o777,0o640)

    def test_09_group_parent(self):
        base = self.fixture.base
        root = base/"data/PPSA81209"
        directory = root/"user"
        directory.mkdir(parents=True)
        ini = directory/"settings.ini"
        first = root/"program.bin"
        first.write_bytes(b"original")
        ini.write_bytes(b"old")
        ini.chmod(0o666)
        (base/"group-a").write_bytes(b"updated")
        (base/"group-b").write_bytes(b"config")
        manifest=base/"two.json"
        manifest.write_text(json.dumps(dict(title=root.name,label="perm",root="data",files=[
            {"local":"group-a","path":"program.bin"},
            {"local":"group-b","path":"user/settings.ini","mode":"0666"}])),encoding="utf-8")
        directory.chmod(0o555)
        def mode():
            self.assertEqual(directory.stat().st_mode & 0o777,0o555)
        try:
            switch=("build","switch",manifest)
            marker=self.fixture.state/"test-build-rename-denied"
            marker.touch()
            try:
                fail=self.call(*switch,code=5)
            finally:
                marker.unlink()
            self.assertTrue(fail["parent_restored"] and fail["rolled_back"])
            self.assertEqual((fail["failed_path"],fail["phase"],fail["errno"]),
                             ("/data/PPSA81209/user/settings.ini","rename",13))
            self.assertEqual((first.read_bytes(),ini.read_bytes()),(b"original",b"old"))
            mode()
            snap=self.call(*switch)["snapshot"]
            self.assertEqual((first.read_bytes(),ini.read_bytes()),(b"updated",b"config"))
            mode()
            self.assertTrue(self.call("build","rollback",snap)["verified"])
            self.assertEqual((first.read_bytes(),ini.read_bytes()),(b"original",b"old"))
            mode()
            self.assertTrue(self.call("build","use",snap)["verified"])
            mode()
        finally:
            directory.chmod(0o755)

    @unittest.skipUnless(os.geteuid() == 0, "仅在隔离的 root 测试进程内设置临时目录属主")
    def test_09_foreign_parent(self):
        # 用真实的不同属主及两种属组关系重现玩家目录的 0755 模式。
        base=self.fixture.base
        for title,gid in (("PPSA81218",os.getegid()),("PPSA81219",64501)):
            root=base/"data"/title
            player=root/"user"
            player.mkdir(parents=True)
            cfg=player/"settings.ini"
            cfg.write_bytes(b"old")
            cfg.chmod(0o666)
            os.chown(player,64500,gid)
            player.chmod(0o755)
            src=base/"settings.ini"
            src.write_bytes(b"single")
            target=f"/data/{title}/user/settings.ini"
            result=self.call("file","put",target,src,"--replace","--mode","0666")
            self.assertTrue(result["parent_restored"])
            self.assertEqual((player.stat().st_uid,player.stat().st_gid,player.stat().st_mode & 0o777),
                             (64500,gid,0o755))
            self.assertEqual(cfg.read_bytes(),b"single")
            (root/"program.bin").write_bytes(b"before")
            src.write_bytes(b"group")
            man=base/"owner.json"
            man.write_text(json.dumps(dict(title=title,label="foreign",root="data",files=[
                {"local":"settings.ini","path":"program.bin"},
                {"local":"settings.ini","path":"user/settings.ini","mode":"0666"}])),encoding="utf-8")
            snap=self.call("build","switch",man)["snapshot"]
            self.assertEqual(cfg.read_bytes(),b"group")
            self.assertEqual(player.stat().st_mode & 0o777,0o755)
            self.assertTrue(self.call("build","rollback",snap)["verified"])
            self.assertEqual((cfg.read_bytes(),(root/"program.bin").read_bytes()),(b"single",b"before"))
            self.assertEqual((player.stat().st_uid,player.stat().st_gid,player.stat().st_mode & 0o777),
                             (64500,gid,0o755))

    def test_09_receipt(self):
        base=self.fixture.base
        root=base/"data/PPSA81210"
        root.mkdir()
        data=b"receipt-test"
        sha=hashlib.sha256(data).hexdigest()
        (self.fixture.state/"files").mkdir(exist_ok=True)
        (self.fixture.state/"files"/("build-"+sha+".bin")).write_bytes(data)
        doc=dict(title=root.name,label="receipt",root="data",
                 files=[dict(path="test.ini",bytes=len(data),sha256=sha,mode="0644")])
        calls=[]
        request=http.client.HTTPConnection.request
        def record(client,method,path,*args,**kwargs):
            calls.append(path)
            return request(client,method,path,*args,**kwargs)
        read=http.client.HTTPResponse.read
        def discard_once(response,*args,**kwargs):
            raw=read(response,*args,**kwargs)
            if len(calls)==1:
                raise ConnectionResetError("模拟回执丢失")
            return raw
        with patch.object(http.client.HTTPConnection,"request",record), patch.object(http.client.HTTPResponse,"read",discard_once):
            result=self.client.call("build/switch",doc)
        self.assertEqual(calls,["/v1/build/switch","/v1/receipt","/v1/build/verify"])
        self.assertTrue(result["receipt_recovered"] and result["verified"])
        self.assertEqual((root/"test.ini").read_bytes(),data)
        self.assertEqual(sum(x["title"]==root.name for x in self.client.call("build/list")["snapshots"]),1)
        calls.clear()
        with patch.object(http.client.HTTPConnection,"request",record), patch.object(http.client.HTTPResponse,"read",discard_once):
            failed=self.rejected("file/delete",{"path":"/data/no-such-directory/missing"},"input")
        self.assertEqual(calls,["/v1/file/delete","/v1/receipt"])
        self.rejected("receipt",{"operation":"build/switch","id":"0"*32},"missing")

    def test_09_build(self):
        base = self.fixture.base
        root = base / "data/PPSA81345"
        (root / "config").mkdir(parents=True)
        a, b = root / "config/a.bin", root / "b.bin"
        a.write_bytes(b"old")
        a.chmod(0o600)
        man = base / "build.json"
        for name in ("a.bin", "b.bin"):
            (base / name).write_bytes(("test-" + name).encode())
        rows = [{"local":"a.bin","path":"config/a.bin","mode":"644"},
                {"local":"b.bin","path":"b.bin","mode":"0755"}]
        def emit(files):
            man.write_text(json.dumps(dict(label="A",title=root.name,root="data",files=files)),encoding="utf-8")
        def original():
            self.assertEqual((a.read_bytes(), a.stat().st_mode & 0o777), (b"old", 0o600))
            self.assertFalse(b.exists())
        switch = ("build", "switch", man)
        for path in ("../bad", "config/A.bin", "/outside"):
            emit([rows[0], {**rows[1],"path":path}])
            self.call(*switch,code=2)
        emit([{**rows[0],"mode":"07777"}])
        self.call(*switch,code=2)
        emit([{**rows[0],"sha256":"0"*64}])
        self.call(*switch,code=5)
        emit(rows)
        original()
        first = self.execute(*switch)
        self.assertTrue(first["verified"])
        self.assertEqual(first["changes"],2)
        self.assertEqual((first["uploaded"],first["check_staging"]),(2,[]))
        snap = first["snapshot"]
        self.assertTrue(self.call("build","verify",snap)["verified"])
        self.assertEqual(self.call(*switch)["action"],"unchanged")
        self.assertEqual((a.read_bytes(),b.read_bytes()),(b"test-a.bin",b"test-b.bin"))
        self.assertEqual((a.stat().st_mode & 0o777,b.stat().st_mode & 0o777),(0o644,0o755))
        b.write_bytes(b"external")
        self.call("build","rollback",snap,code=4)
        self.call("build","verify",snap,code=5)
        self.assertEqual(b.read_bytes(),b"external")
        b.write_bytes(b"test-b.bin")
        self.execute("build","rollback",snap)
        original()
        for flag, code in (("fail",5),("mismatch",5),("stop",7)):
            marker = self.fixture.state / ("test-build-"+flag)
            marker.touch()
            try:
                failure = self.execute(*switch,result=code)
            finally:
                marker.unlink()
            if flag == "stop":
                self.assertTrue(self.call("build","list")["pending"])
                self.call("check",code=4)
                self.assertIsInstance(self.call("appearance","backups",TITLE)["backups"], list)
                self.assertEqual(a.read_bytes(),b"test-a.bin")
                self.assertTrue(self.execute("build","recover")["rolled_back"])
            else:
                self.assertTrue(failure["rolled_back"])
            original()
            self.assertFalse(self.call("build","list")["pending"])
        (base / "a.bin").unlink()
        self.execute("build","use",snap)
        self.assertTrue(self.call("build","verify",snap)["verified"])

    def test_09_follow(self):
        folder = self.fixture.base / "data/PPSA81346/logs"
        folder.mkdir(parents=True)
        live = folder / "demo.log"
        path = "/data/PPSA81346/logs/demo.log"
        game = ("game","follow","demo.log","--title","PPSA81346")
        follow = ("file","follow",path,"--cursor")
        live.write_bytes(b"skip\nfirst\r\n\xe4")
        start = self.call(*game,"--lines","1")
        self.assertEqual(start["lines"],["first"])
        self.assertEqual(self.call(*follow,start["cursor"])["lines"],[])
        with live.open("ab") as f:
            f.write(b"\xb8\xad\nlast")
        live.rename(folder/"demo.log.prev")
        self.assertTrue(self.call(*follow,start["cursor"])["waiting"])
        self.assertTrue(self.call(*game,"--cursor",start["cursor"])["waiting"])
        live.write_bytes(b"new\n")
        first = self.call(*follow,start["cursor"],"--lines","1")
        self.assertTrue(first["more"] and first["rotated"] and not first["gap"])
        self.assertEqual(first["lines"],["\u4e2d"])
        second = self.call(*game,"--cursor",first["cursor"])
        self.assertEqual(second["lines"],["last","new"])
        self.assertEqual(self.call(*follow,second["cursor"])["lines"],[])
        self.call("file","follow",path+".prev","--cursor",first["cursor"],code=2)
        live.write_bytes(b"overwritten\n")
        gap = self.call(*follow,second["cursor"])
        self.assertTrue(gap["gap"])
        self.assertEqual(gap["lines"],["overwritten"])
        with live.open("ab") as f:
            f.write(b"next\n")
        live.rename(folder/"demo.log.1")
        live.write_bytes(b"active\n")
        self.assertEqual(self.call(*follow,gap["cursor"],"--seconds","1")["lines"],["next","active"])

    def test_10_game_export(self):
        base = self.fixture.base
        title = "PPSA79123"
        dest = base / "game.zip"
        data = base / "data" / title
        other = base / "data/games" / title
        (data / "sub/empty").mkdir(parents=True)
        other.mkdir(parents=True)
        (other / "nothing").touch()
        source = data / "sub/中文.bin"
        payload = bytes(range(256)) * 1066
        source.write_bytes(payload)
        source.chmod(0o755)
        args = ("game","export",title,dest)
        result = self.call(*args)
        self.assertEqual((result["files"],result["directories"],result["bytes"]),(2,4,len(payload)))
        self.assertEqual(hashlib.sha256(dest.read_bytes()).hexdigest(),result["sha256"])
        with zipfile.ZipFile(dest) as z:
            self.assertEqual(z.read(f"data/{title}/sub/中文.bin"),payload)
            self.assertIn(f"data/{title}/sub/empty/",z.namelist())
            self.assertIn(f"data/games/{title}/nothing",z.namelist())
            self.assertEqual(z.getinfo("manifest.json").date_time,(1980,1,1,0,0,0))
            meta = json.loads(z.read("manifest.json"))
            row = next(r for r in meta["entries"] if r["path"].endswith(".bin"))
            self.assertEqual(row["mode"],"0755")
            self.assertEqual(row["sha256"],hashlib.sha256(payload).hexdigest())
        self.call(*args,code=2)
        self.assertEqual(hashlib.sha256(dest.read_bytes()).hexdigest(),result["sha256"])
        dest.unlink()
        self.assertEqual(self.call(*args,"--root","games")["files"],1)
        dest.unlink()
        self.call(*args,"--root","homebrew",code=6)
        link = data / "bad"
        link.symlink_to(self.fixture.state,target_is_directory=True)
        self.call(*args,code=6)
        link.unlink()
        (data / "SUB").touch()
        self.call(*args,code=4)
        (data / "SUB").unlink()
        (data / "CON.txt").touch()
        self.call(*args,code=4)
        self.assertFalse(dest.exists())

    def test_10_save_export(self):
        f = self.fixture
        live = f.save / "sdimg_main"
        orig = live.read_bytes()
        content = b"temporary sample" * 18000
        try:
            live.write_bytes(content)
            meta = self.execute("save","backup",TITLE)["manifest"]
        finally:
            live.write_bytes(orig)
        key = meta["snapshot"]
        dest = f.base / "saves.zip"
        args = ("save","export",key,dest)
        request = {"snapshot":key,"manifest_sha256":meta["manifest_sha256"],"index":0,"offset":0}
        self.rejected("save/get",request,"stale")
        receipt = self.call(*args)
        self.assertTrue(receipt["verified"])
        self.assertEqual(receipt["sha256"],hashlib.sha256(dest.read_bytes()).hexdigest())
        with zipfile.ZipFile(dest) as z:
            self.assertEqual(z.read("save/sdimg_main"),content)
            self.assertEqual(json.loads(z.read("manifest.json"))["snapshot"],meta)
            self.assertNotIn(f.save.parents[1].name.encode(),z.read("manifest.json"))
        self.rejected("save/get",{**request,"index":-1},"stale")
        self.rejected("save/get",{**request,"manifest_sha256":"0"*64},"stale")
        dest.unlink()
        (f.state/"saves"/key/"sdimg_main").write_bytes(b"broken")
        self.rejected("save/get",request,"stale")
        self.call(*args,code=5)
        self.assertFalse(dest.exists())
        self.assertEqual(live.read_bytes(),orig)

    def test_10_export_change(self):
        from unittest.mock import patch
        from ps5_link import export_zip, parser
        base = self.fixture.base
        directory = base / "data/PPSA79124"
        directory.mkdir()
        (directory/"a").write_bytes(b"test")
        dest = base/"changing.zip"
        args = parser().parse_args(["game","export",directory.name,str(dest)])
        call = self.client.call
        def changing(op, body):
            result = call(op,body)
            if op == "file/info":
                (directory/"added").touch()
            return result
        before = set(base.iterdir())
        with patch.object(self.client,"call",side_effect=changing):
            with self.assertRaises(Failure) as raised:
                export_zip(self.client,args)
        self.assertEqual(raised.exception.data["code"],"stale")
        self.assertEqual(set(base.iterdir()),before)

    def test_10_custom_data(self):
        root = "/data/savagewind"
        folder = self.fixture.base / root[1:]
        (folder / "logs").mkdir(parents=True)
        (folder / "logs/run.log").write_bytes(b"ready\n")
        (folder / "benchmark/save").mkdir(parents=True)
        self.assertIn("savagewind", self.call("file","list","/data")["directories"])
        self.assertEqual(self.call("game","log","run.log","--dir",root)["lines"], ["ready"])
        self.assertTrue(self.call("game","follow","run.log","--dir",root)["cursor"])
        self.assertEqual(self.call("game","data","--dir",root)["roots"][0]["path"], root)
        sample = self.fixture.base / "temp-test"
        sample.write_bytes(b"test")
        name = root + "/benchmark.txt"
        self.assertTrue(self.call("file","put",name,sample,"--new-only")["verified"])
        self.call("file","put",name,sample,"--new-only",code=4)
        self.assertEqual((folder/"benchmark.txt").read_bytes(),b"test")
        self.assertTrue(self.call("file","delete",name)["verified"])
        self.assertTrue((folder / "benchmark/save").exists())
        self.assertTrue(self.call("file","export",root,self.fixture.base/"custom.zip")["verified"])
        for invalid in ("/data/ps5-link", "/data/pldmgr", "/mnt/usb0/..", "/data/../user"):
            self.rejected("file/list", {"path":invalid}, "input")
        usb = self.fixture.base / "mnt/usb0/测试目录"
        usb.mkdir(parents=True)
        (usb/"hello").write_bytes(b"test")
        self.assertEqual(self.call("file","info","/mnt/usb0/测试目录/hello")["bytes"],4)

    def test_10_many_items(self):
        folder = self.fixture.base / "data/测试 空格"
        folder.mkdir()
        for i in range(2050):
            (folder / str(i)).touch()
        name = "/data/" + folder.name
        self.assertEqual(len(self.call("file","list",name)["files"]),2050)
        page = self.client._request("file/list",{"path":name})
        self.assertTrue(page["more"])
        (folder/"new").touch()
        self.rejected("file/list",{"path":name,"offset":1024,"tag":page["tag"]},"stale")
        self.assertEqual(self.call("file","chmod",name,"0700","-R","--file-mode","0600")["files"],2051)
        self.assertEqual(self.call("file","delete",name,"-R")["removed"],2052)

    def test_10_export_pages(self):
        folder = self.fixture.base/"data/PPSA79125"
        folder.mkdir()
        for i in range(1025):
            (folder/str(i)).touch()
        name = "/data/"+folder.name
        page = self.client.call("file/export-list",{"path":name,"offset":0})
        self.assertTrue(page["more"])
        self.assertEqual(len(page["entries"]),1024)
        body = {"path":name,"offset":1024,"tag":page["tag"]}
        rest = self.client.call("file/export-list",body)
        self.assertEqual(len(rest["entries"]),1)
        self.assertFalse(rest["more"])
        (folder/"new").touch()
        self.rejected("file/export-list",body,"stale")

    def test_11_player_upload(self):
        folder = self.fixture.base / "data/PPSA74123/players/one"
        folder.mkdir(parents=True)
        src = self.fixture.base / "temp-player.ini"
        remote = "/data/PPSA74123/players/one/"
        for mode in (0o555, 0o500, 0o000):
            name = "settings-" + str(mode) + ".ini"
            args = ["file","put",remote+name,src]
            src.write_bytes(b"baseline")
            folder.chmod(mode)
            try:
                made = self.call(*args,"--mode","0644")
                self.assertTrue(made["parent_restored"])
                self.assertEqual(folder.stat().st_mode & 0o777,mode)
                self.call(*args,"--new-only",code=4)
                src.write_bytes(b"updated")
                reply = self.call(*args)
                self.assertTrue(reply["verified"] and reply["parent_restored"])
                self.assertEqual((reply["mode"],reply["previous"]),("0644",made["sha256"]))
                self.assertEqual((self.fixture.state/"files"/reply["backup"]).read_bytes(),b"baseline")
                self.assertEqual(folder.stat().st_mode & 0o777,mode)
                self.call(*args,"--replace",made["sha256"],code=4)
                self.assertEqual(folder.stat().st_mode & 0o777,mode)
            finally:
                folder.chmod(0o700)
            self.assertEqual((folder/name).read_bytes(),b"updated")

    def test_11_player_change(self):
        folder = self.fixture.base/"data/PPSA74124/players"
        folder.mkdir(parents=True)
        name="/data/PPSA74124/players/settings.ini"
        empty={"name":name,"bytes":0,"sha256":hashlib.sha256(b"").hexdigest()}
        folder.chmod(0o555)
        request = self.client.call("file/begin",empty)
        folder.rename(folder.with_name("original"))
        folder.mkdir()
        self.rejected("file/commit",{"upload":request["upload"]},"conflict")
        self.assertFalse((folder/"settings.ini").exists())
        folder.with_name("original").chmod(0o700)
        folder.chmod(0o500)
        try:
            request=self.client.call("file/begin",{**empty,"sha256":"a"*64})
            self.rejected("file/commit",{"upload":request["upload"]},"mismatch")
            self.assertEqual(folder.stat().st_mode & 0o777,0o500)
            self.assertFalse((folder/"settings.ini").exists())
        finally:
            folder.chmod(0o700)

    def test_07z_move_delete_parent_access(self):
        root = self.fixture.base / "data/PPSA74129"
        base = "/data/PPSA74129/"
        src, dst = root / "players", root / "copies"
        src.mkdir(parents=True)
        dst.mkdir()
        (src / "one").write_bytes(b"test")
        (dst / "used").write_bytes(b"keep")
        src.chmod(0o500)
        dst.chmod(0o555)
        try:
            move = ("file","move",base+"players/one")
            self.call(*move,base+"copies/used",code=4)
            self.assertEqual((dst / "used").read_bytes(), b"keep")
            self.assertEqual((src.stat().st_mode & 0o777,dst.stat().st_mode & 0o777),(0o500,0o555))
            result = self.call(*move,base+"copies/two")
            self.assertTrue(result["parent_restored"] and result["destination_parent_restored"])
            self.assertEqual((dst / "two").read_bytes(), b"test")
            self.assertTrue(self.call("file","move",base+"copies/two",base+"copies/three")["parent_restored"])
            self.assertTrue(self.call("file","delete",base+"copies/three")["parent_restored"])
            self.assertEqual((src.stat().st_mode & 0o777,dst.stat().st_mode & 0o777),(0o500,0o555))
        finally:
            src.chmod(0o700)
            dst.chmod(0o700)

    def test_08_wrong_service_headers(self):
        for headers in ({}, {"X-PSLink":"2"}, {"X-PSLink":"3","Origin":"https://example.invalid"}, {"X-PSLink":"3","Host":"example.invalid"}):
            conn = http.client.HTTPConnection(self.client.host,self.client.port,timeout=3)
            conn.request("POST","/v1/health",b"{}", {"Content-Type":"application/json",**headers})
            self.assertEqual(conn.getresponse().status,400)
            conn.close()


if __name__ == "__main__":
    unittest.main(verbosity=2)
