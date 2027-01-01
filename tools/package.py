"""构建 Windows x64 单文件版，按白名单打包并核对归档。"""
from __future__ import annotations

import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import zipfile

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / "dist"
TARGET = "x86_64-pc-windows-msvc"


def digest(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def third_party(metadata: dict, cli_id: str) -> bytes:
    """从已锁定的依赖收集第三方声明，不包含本机路径或项目配置。"""
    nodes = {n["id"]: n for n in metadata["resolve"]["nodes"]}
    seen = set()
    pending = [cli_id]
    while pending:
        current = pending.pop()
        if current in seen:
            continue
        seen.add(current)
        for dep in nodes[current]["deps"]:
            if any(k["kind"] is None for k in dep["dep_kinds"]):
                pending.append(dep["pkg"])

    text = ["PS5 Link · 第三方 Rust 依赖及随附声明\n"]
    for pkg in sorted(metadata["packages"], key=lambda p: (p["name"], p["version"])):
        if pkg["id"] not in seen or not pkg["source"]:
            continue
        directory = Path(pkg["manifest_path"]).parent
        files = sorted(
            f for f in directory.iterdir()
            if f.is_file() and f.name.lower().startswith(
                ("license", "licence", "notice", "copyright", "copying")
            )
        )
        if not files:
            raise RuntimeError(f"缺少第三方声明，请核对 {pkg['name']}")
        text.append(f"\n{'=' * 68}\n{pkg['name']} {pkg['version']}  {pkg['license']}\n")
        for file in files:
            text.append(f"\n--- {file.name} ---\n")
            text.append(file.read_text(encoding="utf-8-sig"))
            text.append("\n")
    return "".join(text).encode("utf-8")


def main() -> None:
    if sys.platform != "win32":
        raise SystemExit("请在安装了 x64 MSVC 工具链的 Windows 上打包")
    env = os.environ.copy()
    # 将依赖中随断言和错误位置嵌入的开发机路径替换为稳定的相对标识。
    cargo_home = Path(env.get("CARGO_HOME", Path.home() / ".cargo")).resolve()
    env["CARGO_ENCODED_RUSTFLAGS"] = "\x1f".join([
        "-C", "target-feature=+crt-static",
        f"--remap-path-prefix={cargo_home}=cargo",
        f"--remap-path-prefix={ROOT}=ps5-link",
    ])
    subprocess.run(
        ["cargo", "build", "--release", "--locked", "--target", TARGET, "-p", "pslink"],
        cwd=ROOT, env=env, check=True,
    )
    metadata = json.loads(subprocess.check_output(
        ["cargo", "metadata", "--locked", "--offline", "--format-version=1", "--filter-platform", TARGET],
        cwd=ROOT, env=env,
    ))
    pkg = next(p for p in metadata["packages"] if p["name"] == "pslink" and not p["source"])
    version = pkg["version"]
    binary = Path(metadata["target_directory"]) / TARGET / "release" / "pslink.exe"
    if subprocess.check_output([binary, "--version"], encoding="utf-8").strip() != f"pslink {version}":
        raise RuntimeError("命令行版本与清单不一致")

    # 明确列举公开文件，禁止把本机配置、运行日志和样例数据带入压缩包。
    docs = [
        "CONTRIBUTING.md", "pslink.example.toml", f"docs/verification-v{version}.md",
    ]
    content = {name: (ROOT / name).read_bytes() for name in docs}
    # 保留旧版发行包内原有的相对路径，避免引用主分支的新版说明。
    legacy = (ROOT / f"docs/v{version}.md").read_text(encoding="utf-8")
    legacy = legacy.replace("(../", "(").replace(f"(design-v{version}.md)", "(docs/design.md)")
    content["README.md"] = legacy.replace("(verification-", "(docs/verification-").encode("utf-8")
    content["docs/design.md"] = (ROOT / f"docs/design-v{version}.md").read_bytes()
    content["pslink.exe"] = binary.read_bytes()
    for private in (ROOT, cargo_home, Path.home()):
        for value in (str(private), private.as_posix()):
            if value.encode("utf-8") in content["pslink.exe"]:
                raise RuntimeError("可执行文件仍有本机绝对目录，已中止打包")
    content["THIRD_PARTY_NOTICES.txt"] = third_party(metadata, pkg["id"])
    content["SHA256SUMS.txt"] = "".join(
        f"{digest(content[name])}  {name}\n" for name in sorted(content)
    ).encode("utf-8")

    OUT.mkdir(exist_ok=True)
    package = OUT / f"PS5-Link-v{version}-windows-x86_64.zip"
    with zipfile.ZipFile(package, "w") as archive:
        for name, data in sorted(content.items()):
            # 固定文件时间，重复打包相同内容时归档保持一致。
            entry = zipfile.ZipInfo(name, (1980, 1, 1, 0, 0, 0))
            archive.writestr(entry, data, compress_type=zipfile.ZIP_DEFLATED, compresslevel=9)
    with zipfile.ZipFile(package) as archive:
        if sorted(archive.namelist()) != sorted(content):
            raise RuntimeError("归档文件列表不一致")
        for name, data in content.items():
            if archive.read(name) != data:
                raise RuntimeError(f"归档校验失败 {name}")
    (OUT / "pslink.exe").write_bytes(content["pslink.exe"])
    for file in (package, OUT / "pslink.exe"):
        line = f"{digest(file.read_bytes())}  {file.name}\n"
        (OUT / (file.name + ".sha256")).write_text(line, encoding="utf-8", newline="\n")
        print(line.strip())


if __name__ == "__main__":
    main()
