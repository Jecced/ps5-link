"""从锁定的源码、主机程序和 Skill 生成可回读核验的本地候选包。"""
from __future__ import annotations

import argparse
import io
import json
from pathlib import Path, PurePosixPath
import re
import tempfile
import zipfile

from native_deps import ROOT, materialize, sha

VERSION = "0.5.5"
BUILD = ROOT / "target/ps5-link"
OUT = ROOT / "dist" / ("v" + VERSION)
SKILL = ("SKILL.md", "agents/openai.yaml", "scripts/ps5_link.py")
ELFS = ("pslink.elf", "addons/pslinkclock.elf", "addons/pslinkspace.elf")
NATIVE = (
    "apps/console/addons.h", "apps/console/appearance.c", "apps/console/backend.c", "apps/console/builds.c", "apps/console/common.c",
    "apps/console/deps.json", "apps/console/files.c", "apps/console/game.c",
    "apps/console/packages.c", "apps/console/payloads.c", "apps/console/pslink.h",
    "apps/console/saves.c", "apps/console/server.c", "apps/addons/report.c",
    "tools/build_console.sh", "tools/build_addons.sh", "tools/native_deps.py",
)
SOURCES = NATIVE + (
    "apps/.clang-format", "tools/package_console.py", "tests/integration.py",
    "tests/fixture.py", "tests/test_changes.py", "tests/test_art_conversion.py", "tests/test_skill.py", "tests/test_package.py",
)
DOCS = ("README.md", "docs/design.md", "docs/verification-v0.2.0.md", "docs/verification-v0.3.0.md", "docs/verification-v0.3.1.md", "docs/verification-v0.3.2.md", "docs/verification-v0.3.3.md", "docs/verification-v0.3.4.md", "docs/verification-v0.3.5.md", "docs/verification-v0.3.6.md", "docs/verification-v0.4.0.md", "docs/verification-v0.4.1.md", "docs/verification-v0.5.0.md", "docs/verification-v0.5.1.md", "docs/verification-v0.5.2.md", "docs/verification-v0.5.3.md", "docs/verification-v0.5.4.md", "docs/verification-v0.5.5.md", "CONTRIBUTING.md")
STAMP = BUILD / "build.json"


def read(base: Path, key: str) -> bytes:
    path = base / key
    if not path.is_file() or path.is_symlink() or not path.resolve().is_relative_to(base.resolve()):
        raise ValueError(f"缺少清单文件或指向外部 {key}")
    return path.read_bytes()


def validate(key: str, data: bytes):
    parts = PurePosixPath(key)
    if parts.is_absolute() or ".." in parts.parts or "\\" in key or ":" in key:
        raise ValueError(f"无效的归档路径 {key}")
    if key.endswith(".elf"):
        if (len(data) < 64 or data[:6] != b"\x7fELF\x02\x01" or data[18:20] != b"\x3e\x00"
                or b"libSceLibcInternal.sprx" not in data or b"simulate-failure" in data):
            raise ValueError(f"主机程序格式不符合预期 {key}")
    else:
        text = data.decode("utf-8")
        if text.startswith("\ufeff") or "\r" in text or "\x00" in text:
            raise ValueError(f"需要无 BOM 的 UTF-8 和 LF {key}")
    for private in (ROOT, Path.home()):
        for value in (str(private), private.as_posix()):
            if len(value) > 5 and value.encode() in data:
                raise ValueError(f"检测到开发机路径 {key}")
    if re.search(rb"(?i)(?:[a-z]:[\\/](?:users|dev)[\\/]|/mnt/[a-z]/(?:dev|users)/|"
                 rb"-----BEGIN [A-Z ]*PRIVATE KEY-----|github_pat_[a-z0-9_]{20,}|gh[pousr]_[a-z0-9]{20,})", data):
        raise ValueError(f"检测到本地信息 {key}")
    # 脚本允许出现私网网段常量，拒绝打包实际主机地址。
    addresses = re.findall(rb"(?<![\d.])(?:10|172|192)\.\d{1,3}\.\d{1,3}\.\d{1,3}(?![\d.])", data)
    if any(a not in (b"10.0.0.0", b"172.16.0.0", b"192.168.0.0") for a in addresses):
        raise ValueError(f"出现不应入包的设备地址 {key}")


def build_fingerprint() -> dict:
    src = {p.name for p in (ROOT / "apps/console").glob("*.c")}
    if src != {Path(x).name for x in NATIVE if x.startswith("apps/console/") and x.endswith(".c")}:
        raise ValueError("原生源文件与许可清单不一致")
    files = {f: sha(read(ROOT, f)) for f in NATIVE}
    binaries = {f: read(BUILD, f) for f in ELFS}
    for path, binary in binaries.items():
        validate(path, binary)
        files[path] = sha(binary)
    if VERSION.encode() not in binaries["pslink.elf"] or b"libSceSystemService.sprx" not in binaries["pslink.elf"]:
        raise ValueError("主程序版本或应用服务依赖异常")
    header = read(ROOT, "apps/console/addons.h").split(b"#else")[-1]
    for addon in ELFS[1:]:
        if files[addon].encode() not in header:
            raise ValueError(f"示例工具的摘要未登记 {addon}")
    return {"version": VERSION, "inputs": files}


def notices(deps: dict[str, bytes]) -> bytes:
    licenses = {
        "picohttpparser": deps["picohttpparser/picohttpparser.h"].split(b"*/", 1)[0] + b"*/",
        "cJSON": deps["cJSON/LICENSE"],
        "sha-2": deps["sha-2/LICENSE.md"],
        "sdk": deps["sdk/LICENSE"],
    }
    parts = ["PS5 Link v" + VERSION + " · 第三方组件与许可证文本"]
    for entry in json.loads(read(ROOT, "apps/console/deps.json")):
        name = entry["repo"].split("/")[1]
        parts.append(f"{entry['repo']}  https://github.com/{entry['repo']}/tree/{entry['commit']}")
        parts.append(licenses[name].decode("utf-8").replace("\r\n", "\n").rstrip())
    return ("\n\n".join(parts) + "\n").encode()


def sums(files: dict[str, bytes]) -> bytes:
    return "".join(f"{sha(data)}  {key}\n" for key, data in sorted(files.items())).encode()


def make_zip(files: dict[str, bytes]) -> bytes:
    out = io.BytesIO()
    with zipfile.ZipFile(out, "w") as archive:
        for name, data in sorted(files.items()):
            validate(name, data)
            info = zipfile.ZipInfo(name, (1980, 1, 1, 0, 0, 0))
            info.create_system = 3
            info.external_attr = (0o100755 if name.endswith((".elf", ".sh")) else 0o100644) << 16
            # 归档不足 1 MiB。直接存储可消除不同 Python 压缩库引起的字节差异。
            archive.writestr(info, data, compress_type=zipfile.ZIP_STORED)
    packed = out.getvalue()
    verify_zip(packed, files)
    return packed


def verify_zip(blob: bytes, expected: dict[str, bytes]):
    with zipfile.ZipFile(io.BytesIO(blob)) as archive:
        if sorted(archive.namelist()) != sorted(expected) or archive.testzip() is not None:
            raise ValueError("归档条目或 CRC 与清单不一致")
        for key in expected:
            if archive.read(key) != expected[key]:
                raise ValueError(f"回读校验失败 {key}")


def contents():
    deps = materialize(True)
    if not STAMP.exists() or json.loads(STAMP.read_text(encoding="utf-8")) != build_fingerprint():
        raise ValueError("源文件或构建产物有变动，需重新构建")
    skill = {"ps5-link/" + f: read(ROOT / "skills/ps5-link", f) for f in SKILL}
    if VERSION.encode() not in skill["ps5-link/scripts/ps5_link.py"]:
        raise ValueError("Skill 版本不匹配")
    full = {p: read(ROOT, p) for p in SOURCES + DOCS}
    full.update({k: read(BUILD, k) for k in ELFS})
    full.update({"skills/" + k: v for k, v in skill.items()})
    full["THIRD_PARTY_NOTICES.txt"] = notices(deps)
    full["SHA256SUMS.txt"] = sums(full)
    return {
        f"PS5-Link-v{VERSION}-candidate.zip": full,
        f"PS5-Link-Skill-v{VERSION}.zip": skill,
    }


def publish(path: Path, data: bytes):
    if path.is_symlink():
        raise ValueError("输出文件是链接，已停止")
    with tempfile.NamedTemporaryFile(dir=path.parent, delete=False) as file:
        tmp = Path(file.name)
        file.write(data)
    try:
        tmp.replace(path)
        if path.read_bytes() != data:
            raise ValueError(f"输出文件回读失败 {path.name}")
    finally:
        tmp.unlink(missing_ok=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--stamp", action="store_true", help="由构建脚本记录本次输入")
    mode.add_argument("--check", action="store_true", help="只核对已有归档和摘要")
    args = parser.parse_args()
    if args.stamp:
        publish(STAMP, (json.dumps(build_fingerprint(), sort_keys=True, indent=2) + "\n").encode())
        return
    if OUT.is_symlink() or OUT.parent.is_symlink():
        raise ValueError("输出目录不能是链接")
    if not args.check:
        OUT.mkdir(parents=True, exist_ok=True)
    for name, files in contents().items():
        target = OUT / name
        checksum = OUT / (name + ".sha256")
        if not args.check:
            data = make_zip(files)
            publish(target, data)
            publish(checksum, sums({name: data}))
        blob = read(OUT, name)
        verify_zip(blob, files)
        if sums({name: blob}) != read(OUT, checksum.name):
            raise ValueError(f"归档摘要不匹配 {name}")
        print(f"{sha(blob)}  {name}  ({len(files)} 项)")


if __name__ == "__main__":
    main()
