#!/usr/bin/env bash
# 可选示例的源码和摘要均固定。PS5 程序不会接受任意文件作为可执行模块。
set -euo pipefail
cd "$(dirname "$0")/.."
dest=target/ps5-link/addons
mkdir -p "$dest"
compiler="$PS5_PAYLOAD_SDK/bin/prospero-clang"
"$compiler" -std=gnu11 -O2 -Wall -Wextra -Werror -ffile-prefix-map="$PWD"=. \
    -DSPACE_REPORT apps/addons/report.c -o "$dest/pslinkspace.elf"
"$compiler" -std=gnu11 -O2 -Wall -Wextra -Werror -ffile-prefix-map="$PWD"=. \
    apps/addons/report.c -o "$dest/pslinkclock.elf"
sha256sum "$dest"/pslink{clock,space}.elf
