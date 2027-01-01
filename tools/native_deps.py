"""按锁定的源码版本获取原生依赖。构建过程只读、离线核对文件。"""
from __future__ import annotations

import argparse
import hashlib
import json
from pathlib import Path
import re
import tempfile
import urllib.request

ROOT = Path(__file__).resolve().parents[1]
CACHE = ROOT / "target/console-deps"
LOCK = ROOT / "apps/console/deps.json"
SOURCES = {
    "h2o/picohttpparser": {"picohttpparser.c", "picohttpparser.h"},
    "DaveGamble/cJSON": {"cJSON.c", "cJSON.h", "LICENSE"},
    "amosnier/sha-2": {"sha-256.c", "sha-256.h", "LICENSE.md"},
    "ps5-payload-dev/sdk": {"LICENSE"},
}


def sha(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def dependencies():
    locked = json.loads(LOCK.read_text(encoding="utf-8"))
    if len(locked) != len(SOURCES) or {d["repo"] for d in locked} != SOURCES.keys():
        raise ValueError("依赖目录与预期不一致")
    for item in locked:
        repo, commit = item["repo"], item["commit"]
        if not re.fullmatch(r"[0-9a-f]{40}", commit) or item["files"].keys() != SOURCES[repo]:
            raise ValueError(f"{repo} 的版本或文件名不匹配")
        for name, expected in item["files"].items():
            if not re.fullmatch(r"[0-9a-f]{64}", expected):
                raise ValueError(f"{name} 摘要格式错误")
            yield repo, commit, name, expected


def materialize(check: bool, cache: Path = CACHE):
    entries = {}
    if cache.is_symlink() or cache.parent.is_symlink():
        raise ValueError("缓存目录不能是符号链接")
    for repo, commit, name, expected in dependencies():
        key = repo.split("/")[1] + "/" + name
        path = cache / key
        if path.parent.is_symlink() or path.is_symlink():
            raise ValueError(f"不使用链接文件 {key}")
        if path.exists():
            data = path.read_bytes()
            if sha(data) != expected:
                raise ValueError(f"本地依赖摘要不符，保留原文件 {key}")
        elif check:
            raise FileNotFoundError(f"缺少 {key}，请先运行 python3 tools/native_deps.py")
        else:
            url = f"https://raw.githubusercontent.com/{repo}/{commit}/{name}"
            with urllib.request.urlopen(url, timeout=30) as resp:
                data = resp.read(1024 * 1024)
            if sha(data) != expected:
                raise ValueError(f"远端摘要不符 {key}")
            path.parent.mkdir(parents=True, exist_ok=True)
            with tempfile.NamedTemporaryFile(dir=path.parent, delete=False) as file:
                temp = Path(file.name)
                file.write(data)
            try:
                if path.exists() or path.is_symlink():
                    raise FileExistsError(key)
                temp.replace(path)
            finally:
                temp.unlink(missing_ok=True)
        entries[key] = data
    return entries


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--check", action="store_true", help="离线检查，不下载")
    count = len(materialize(parser.parse_args().check))
    print(f"已核对 {count} 个原生依赖文件")
