"""使用目录副本、空白图片和无执行能力的样本，绝不连接主机。"""
from __future__ import annotations

import hashlib
import json
import struct
import subprocess
import sys
import unittest
import zlib

from fixture import Fixture, TITLE, NEW, SKILL, entry, BASE_ORDER


def blank_png(width, height):
    def chunk(name, payload):
        return struct.pack(">I", len(payload)) + name + payload + struct.pack(">I", zlib.crc32(name + payload))
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">2I5B", width, height, 8, 2, 0, 0, 0)) +
            chunk(b"IDAT", zlib.compress(bytes((1 + 3 * width) * height))) + chunk(b"IEND", b""))


def blank_dds():
    data = bytearray(148 + 3840 * 2160)
    struct.pack_into("<4s7I", data, 0, b"DDS ", 124, 0x81007, 2160, 3840, 8294400, 0, 1)
    struct.pack_into("<II4s", data, 76, 32, 4, b"DX10")
    struct.pack_into("<I", data, 108, 0x1000)
    struct.pack_into("<5I", data, 128, 98, 3, 0, 1, 0)
    data[148::16] = b"\x40" * (3840 * 2160 // 16)
    return data


class Changes(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.f = Fixture()
        cls.addClassCleanup(cls.f.close)
        cls.f.start()

    def setUp(self):
        f = self.f
        self.meta = f.base / "user/appmeta" / TITLE
        self.sys = f.base / "user/app" / TITLE / "sce_sys"
        self.source = f.base / "data/homebrew" / TITLE / "sce_sys"
        self.dirs = [self.meta, self.sys, self.source]
        self.original = json.dumps({"titleId": TITLE, "unrelated": [9, 8], "localizedParameters": {
            "defaultLanguage": "en-US", "en-US": {"titleName": "original"}}}).encode()
        for folder in self.dirs:
            folder.mkdir(parents=True, exist_ok=True)
            (folder / "param.json").write_bytes(self.original)
            for name in ("icon0.png", "pic0.dds", "pic1.dds"):
                (folder / name).write_bytes(b"original " + name.encode())
        f.games = [dict(entry(TITLE), source_type="folder"), entry(NEW)]
        f.order = BASE_ORDER
        self.config = f.state / "approved-apps.json"
        self.sample = f.base / "timer.elf"
        self.sample.write_bytes(b"non executable fixture")
        self.approved = {"module": "timer", "filename": self.sample.name,
                         "sha256": hashlib.sha256(self.sample.read_bytes()).hexdigest()}
        self.config.write_text(json.dumps({"apps": [self.approved]}), encoding="utf-8")

    def tearDown(self):
        self.assertIsNone(self.f.failure)
        self.assertIsNone(self.f.process.poll())

    def cli(self, *args, code=0):
        p = subprocess.run([sys.executable, "-B", SKILL, "--ps5", self.f.link.address, *args],
                           capture_output=True, timeout=40, encoding="utf-8")
        self.assertEqual(p.returncode, code, p.stdout + p.stderr)
        return json.loads(p.stdout)

    def apply(self, *args, code=0):
        p = self.cli(*args)
        self.assertEqual(p["action"], "preview")
        return self.cli(*args, "--apply", p["confirm"], code=code)

    def test_local_app(self):
        self.apply("file", "put", self.sample.name, self.sample)
        self.assertTrue(self.apply("payload", "install", "timer")["verified"])
        ack = self.apply("payload", "launch", "timer")
        self.assertTrue(ack["accepted"])
        self.assertFalse(ack["verified"])
        self.apply("payload", "enable", "timer")
        self.assertEqual(self.f.order, BASE_ORDER + ",local/timer")
        self.apply("payload", "move", "timer", "--after", "web-file-mgr")
        self.assertEqual(self.f.order.split(",")[2], "local/timer")
        self.apply("payload", "move", "timer", "--position", "2")
        self.assertEqual(self.f.order.split(",")[1], "local/timer")
        self.assertEqual(self.cli("payload", "uninstall", "timer", code=6)["code"], "protected")
        self.apply("payload", "disable", "timer")
        self.assertEqual(self.f.order, BASE_ORDER)
        self.apply("payload", "uninstall", "timer")
        self.assertFalse(self.f.slots)
        self.assertTrue((self.f.state / "files/timer.elf").exists())

    def test_config(self):
        for override in ({"module": "system"}, {"filename": "../bad.elf"}, {"sha256": "x"}):
            self.config.write_text(json.dumps({"apps": [dict(self.approved, **override)]}), encoding="utf-8")
            self.assertFalse(self.cli("payload", "list")["catalog_valid"])
            self.assertEqual(self.cli("payload", "install", "timer", code=6)["code"], "catalog")
        self.config.write_text(json.dumps({"apps": [self.approved] * 2}), encoding="utf-8")
        self.assertFalse(self.cli("payload", "list")["catalog_valid"])

    def test_existing_app_digest(self):
        f = self.f
        folder = f.modules / "timer"
        folder.mkdir()
        binary = folder / "timer.elf"
        binary.write_bytes(self.sample.read_bytes())
        f.slots["local/timer"] = {"slot": "local/timer", "kind": "local", "filename": "timer.elf",
                                  "path": "./data/pldmgr/payloads/local/timer/timer.elf"}
        try:
            p = self.cli("payload", "enable", "timer")
            binary.write_bytes(b"changed")
            self.cli("payload", "enable", "timer", "--apply", p["confirm"], code=4)
            self.cli("payload", "launch", "timer", code=4)
            self.assertEqual(self.f.order, BASE_ORDER)
        finally:
            binary.unlink()
            folder.rmdir()
            f.slots.pop("local/timer")

    def test_insert_before_protected_boundary(self):
        original = "local/system,local/web-file-mgr,local/system2"
        self.f.order = original
        self.apply("payload", "install", "pslinkclock")
        self.apply("payload", "enable", "pslinkclock", "--after", "web-file-mgr")
        self.assertEqual(self.f.order, "local/system,local/web-file-mgr,local/pslinkclock,local/system2")
        self.apply("payload", "disable", "pslinkclock")
        self.assertEqual(self.f.order, original)
        self.apply("payload", "uninstall", "pslinkclock")

    def test_language_and_restore(self):
        self.assertEqual(len(self.cli("appearance", "inspect", TITLE)["name"]), 3)
        result = self.apply("appearance", "rename", TITLE, "新标题")
        self.assertFalse(result["display_verified"])
        report = self.cli("appearance", "inspect", TITLE)
        for row in report["name"]:
            self.assertEqual(row["titles"]["zh-Hans"], "新标题")
        for d in self.dirs:
            meta = json.loads((d / "param.json").read_bytes())
            self.assertEqual(meta["localizedParameters"]["zh-Hans"]["titleName"], "新标题")
            self.assertEqual(meta["localizedParameters"]["en-US"]["titleName"], "original")
            self.assertEqual(meta["unrelated"], [9, 8])
        self.assertIn(result["backup"], {x["snapshot"] for x in self.cli("appearance", "backups", TITLE)["backups"]})
        self.apply("appearance", "restore", TITLE, result["backup"])
        self.assertTrue(all((d / "param.json").read_bytes() == self.original for d in self.dirs))

    def test_images(self):
        for kind, name in (("icon", "icon0.png"), ("cover", "pic0.dds"), ("splash", "pic1.dds")):
            with self.subTest(kind=kind):
                src = self.f.base / name
                src.write_bytes(blank_png(512, 512) if kind == "icon" else blank_dds())
                args = ("appearance", "image", TITLE, kind, src)
                before = self.cli("file", "list")
                p = self.cli(*args)
                self.assertEqual(before, self.cli("file", "list"))
                result = self.cli(*args, "--apply", p["confirm"])
                self.assertEqual(result["copies"], 3)
                for d in self.dirs:
                    self.assertEqual((d / name).read_bytes(), src.read_bytes())
                self.assertEqual(self.cli(*args)["action"], "unchanged")
                self.apply("appearance", "restore", TITLE, result["backup"])
                self.assertTrue(all((d / name).read_bytes() == b"original " + name.encode() for d in self.dirs))

    def test_invalid_art(self):
        src = self.f.base / "broken.png"
        raw = bytearray(blank_png(512, 512))
        raw[44] ^= 1
        src.write_bytes(raw)
        self.apply("appearance", "image", TITLE, "icon", src, code=2)
        self.assertEqual((self.meta / "icon0.png").read_bytes(), b"original icon0.png")

    def test_preview_conflict(self):
        args = ("appearance", "rename", TITLE, "changed")
        p = self.cli(*args)
        (self.sys / "param.json").write_bytes(self.original + b" ")
        self.cli(*args, "--apply", p["confirm"], code=4)
        self.f.games[0]["mounted"] = True
        self.cli(*args, code=4)
        self.f.games[0]["mounted"] = False
        (self.sys / "param.json").write_bytes(self.original.replace(TITLE.encode(), NEW.encode()))
        self.cli(*args, code=4)
        self.assertEqual((self.meta / "param.json").read_bytes(), self.original)

    def test_rollback(self):
        marker = self.f.state / "art-fail"
        marker.touch()
        try:
            self.apply("appearance", "rename", TITLE, "测试", code=6)
        finally:
            marker.unlink()
        self.assertTrue(all((d / "param.json").read_bytes() == self.original for d in self.dirs))
        self.assertFalse((self.f.state / "appearance/pending.json").exists())

    def test_pending_recovery(self):
        r = self.apply("appearance", "rename", TITLE, "临时名称")
        (self.sys / "param.json").write_bytes(self.original)
        marker = self.f.state / "appearance/pending.json"
        marker.write_text(json.dumps({"snapshot": r["backup"], "title": TITLE}), encoding="utf-8")
        self.assertTrue(self.cli("check", code=4)["appearance_pending"])
        self.cli("game", "launch", TITLE, code=4)
        self.cli("appearance", "rename", TITLE, "阻止", code=4)
        self.apply("appearance", "restore", TITLE, r["backup"])
        self.assertFalse(marker.exists())
        self.assertTrue(all((d / "param.json").read_bytes() == self.original for d in self.dirs))

    def test_restore_changed(self):
        r = self.apply("appearance", "rename", TITLE, "临时名称")
        path = self.meta / "param.json"
        path.write_bytes(self.original + b" ")
        self.cli("appearance", "restore", TITLE, r["backup"], code=4)
        self.assertEqual(path.read_bytes(), self.original + b" ")

    def test_ps4_metadata(self):
        folder = self.f.base / "user/appmeta" / NEW
        folder.mkdir(exist_ok=True)
        sfo = bytearray(144)
        struct.pack_into("<4sIIII", sfo, 0, b"\0PSF", 257, 52, 80, 2)
        struct.pack_into("<HHIII", sfo, 20, 0, 0x204, 10, 16, 0)
        struct.pack_into("<HHIII", sfo, 36, 9, 0x204, 4, 48, 16)
        sfo[52:70] = b"TITLE_ID\0TITLE_11\0"
        sfo[80:89] = NEW.encode()
        sfo[96:99] = b"old"
        path = folder / "param.sfo"
        path.write_bytes(sfo)
        self.cli("appearance", "rename", NEW, "大" * 20, code=4)
        r = self.apply("appearance", "rename", NEW, "新标题")
        self.assertEqual(path.read_bytes()[96:105], "新标题".encode())
        self.apply("appearance", "restore", NEW, r["backup"])
        self.assertEqual(path.read_bytes(), sfo)
        (folder / "pic0.png").write_bytes(b"old")
        source = self.f.base / "cover.png"
        source.write_bytes(blank_png(1920, 1080))
        self.apply("appearance", "image", NEW, "cover", source)
        self.assertEqual((folder / "pic0.png").read_bytes(), source.read_bytes())


if __name__ == "__main__":
    unittest.main(verbosity=2)
