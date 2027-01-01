"""候选包生成和隐私边界。需要先完成本地构建。"""
from __future__ import annotations

import io
from pathlib import Path
import sys
import tempfile
import unittest
import zipfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import package_console as pkg
import native_deps


class PackageTests(unittest.TestCase):
    def test_dependency_cache(self):
        cache = native_deps.materialize(True)
        with tempfile.TemporaryDirectory() as folder:
            dest = Path(folder)
            for name, data in cache.items():
                real = dest / name
                real.parent.mkdir(parents=True, exist_ok=True)
                real.write_bytes(data)
            self.assertEqual(native_deps.materialize(True, dest), cache)
            real.write_bytes(b"bad")
            with self.assertRaises(ValueError):
                native_deps.materialize(True, dest)
            self.assertEqual(real.read_bytes(), b"bad")

    def test_no_private_content(self):
        for key in ("../private", "/tmp/file", "/".join(("D:", "sample", "file")), "data\\device"):
            with self.assertRaises(ValueError):
                pkg.validate(key, b"")
        for data in (b"\xef\xbb\xbftext", b"line\r\n", b"\\".join((b"C:", b"Users", b"example")), b"/".join((b"/mnt", b"d", b"dev", b"project")),
                     ".".join(("192", "168", "11", "234")).encode(), b"ghp_" + b"A" * 24):
            with self.assertRaises(ValueError):
                pkg.validate("README.md", data)

    def test_no_substitute_artifact(self):
        with self.assertRaises(ValueError):
            pkg.validate("pslink.elf", b"not an executable")
        for path in pkg.ELFS:
            pkg.validate(path, pkg.read(pkg.BUILD, path))

    def test_archives(self):
        packages = pkg.contents()
        self.assertEqual(len(packages), 2)
        skill, full = sorted(packages.values(), key=len)
        self.assertEqual(set(skill), {"ps5-link/" + f for f in pkg.SKILL})
        self.assertEqual(len(skill), 3)
        for key in skill:
            self.assertEqual(skill[key], full["skills/" + key])
        self.assertEqual(full["SHA256SUMS.txt"], pkg.sums({k: v for k, v in full.items() if k != "SHA256SUMS.txt"}))
        for name in full:
            self.assertFalse(name.endswith((".exe", ".ini", ".toml", ".sav", ".key", ".log", ".pyc", ".pkg")))
            self.assertNotIn("backups/", name)
            self.assertNotIn("target/", name)
            self.assertNotIn("peers.txt", name)

    def test_zip_repeatable(self):
        for files in pkg.contents().values():
            first = pkg.make_zip(files)
            self.assertEqual(first, pkg.make_zip(dict(reversed(list(files.items())))))
            pkg.verify_zip(first, files)
            changed = dict(files)
            changed[next(iter(changed))] = b"changed"
            with self.assertRaises(ValueError):
                pkg.verify_zip(first, changed)
            blob = io.BytesIO(first)
            with zipfile.ZipFile(blob, "a") as archive:
                archive.writestr("unexpected.txt", b"ignored")
            with self.assertRaises(ValueError):
                pkg.verify_zip(blob.getvalue(), files)


if __name__ == "__main__":
    unittest.main(verbosity=2)
