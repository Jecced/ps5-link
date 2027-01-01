#!/usr/bin/env bash
# 从仓库根目录构建。WSL 下可指定 PS5_PAYLOAD_SDK，--host 只生成回环测试程序。
set -euo pipefail
cd "$(dirname "$0")/.."
dest=target/ps5-link
src=apps/console
deps=target/console-deps
if [[ $# -gt 1 || ($# -eq 1 && "$1" != "--host") ]]; then
    echo "用法：bash tools/build_console.sh [--host]" >&2
    exit 2
fi
python3 tools/native_deps.py --check
mkdir -p "$dest"
common=(-std=gnu11 -O2 -Wall -Wextra -Werror -DCJSON_NESTING_LIMIT=16 -I"$src" -I"$deps/cJSON" -I"$deps/picohttpparser" -I"$deps/sha-2" -ffile-prefix-map="$PWD"=.)
libraries=("$deps/cJSON/cJSON.c" "$deps/picohttpparser/picohttpparser.c" "$deps/sha-2/sha-256.c")
sources=("$src"/{appearance,backend,builds,common,files,game,packages,payloads,saves,server}.c)
if [ "${1:-}" = "--host" ]; then
    cc "${common[@]}" -DPSL_TEST "${sources[@]}" "${libraries[@]}" -lm -o "$dest/host-test"
else
    bash tools/build_addons.sh
    cc="$PS5_PAYLOAD_SDK/bin/prospero-clang"
    "$cc" -Wno-unreachable-code-generic-assoc "${common[@]}" "${sources[@]}" "${libraries[@]}" -lSceSystemService -lSceUserService -o "$dest/pslink.elf"
    python3 -B tools/package_console.py --stamp
    sha256sum "$dest/pslink.elf"
fi
