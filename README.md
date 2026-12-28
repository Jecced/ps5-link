# PS5 Link

`pslink` 是一个在电脑上运行的局域网文件工具。v0.1.0 可以列目录、上传单个文件、备份、校验和还原文本配置。它直接连接 PS5 上已运行的 [Web File Manager v1.18](https://github.com/owendswang/ps5-web-file-manager/tree/v1.18)，无需启动 PS5Upload 桌面端、引擎或 Helper。

**已在 Windows x64 和 PS5 实机上验证。** 本版需要 Web File Manager。没有游戏启动、关闭、进程调试、存档挂载或整目录同步功能。

## 先读目录

解压 Windows 包，打开 PowerShell。将下面的占位值换成主机的局域网 IPv4。使用一个单独的项目目录作为工作区。

```powershell
$env:PSLINK_HOST = "<主机的局域网 IPv4>"
$env:PSLINK_ROOT = "/data/ps5-link"
.\pslink.exe status
.\pslink.exe doctor
```

`status` 显示文件服务版本和任务占用情况。`doctor` 检查工作区是否可读。目录还不存在时，它会列出缺少的目录，直到执行带 `--mkdir` 的上传才会创建。

也可以复制 [示例配置](pslink.example.toml) 为 `ps5.local.toml`，填入地址，然后执行 `.\pslink.exe --config .\ps5.local.toml doctor`。指定 `$env:PSLINK_CONFIG = ".\ps5.local.toml"` 后，该 PowerShell 会话中的后续命令会沿用配置。优先级依次为命令行、环境变量、指定的 TOML 文件、默认值。命令不会自动读取当前目录中的配置。

## 上传、下载和校验

下面的示例在一个空工作区中操作自己生成的样例文件。所有远程路径都相对于工作区，使用正斜杠。每次示例请选用新的本地文件名。

```powershell
[IO.File]::WriteAllText("$PWD\demo-v1.ini", "language=zh-Hans" + [char]10)
.\pslink.exe push demo-v1.ini demo.ini --mkdir --dry-run
.\pslink.exe push demo-v1.ini demo.ini --mkdir
.\pslink.exe ls
.\pslink.exe verify demo-v1.ini demo.ini
.\pslink.exe pull demo.ini original.ini
```

上传默认只新增。文件会先以随机临时名写入目标目录，通过 SHA-256 校验后再改名并回读。下载会读取远端两次，核对本地副本，并在同目录生成 `original.ini.pslink.json`。本地目标或清单已存在时停止。

| 命令 | 用途 |
| --- | --- |
| `status` | 检查文件服务、版本和当前任务 |
| `doctor` | 只读检查目录和传输条件，不试写 |
| `ls [目录]` | 列出文件名、类型和大小，默认工作区根目录 |
| `push 本地 远程` | 新增文件。可用 `--mkdir` 建目录、`--dry-run` 预览、`--restore` 核对备份清单 |
| `pull 远程 本地` | 下载备份并生成清单 |
| `verify 本地 远程` | 比较字节数和 SHA-256 |

## 修改并还原配置

只在工作区由你独占写入时操作。先检查预览，确认目标路径、旧哈希和备份文件名。下面使用刚才备份的哈希作为修改前提，若远端已变化，程序会停止。

```powershell
[IO.File]::WriteAllText("$PWD\demo-v2.ini", "language=en" + [char]10)
$old = (Get-Content .\original.ini.pslink.json -Raw -Encoding UTF8 | ConvertFrom-Json).sha256
.\pslink.exe push demo-v2.ini demo.ini --replace-text $old --backup before-change.ini --dry-run
.\pslink.exe push demo-v2.ini demo.ini --replace-text $old --backup before-change.ini
```

确认修改成功后，用新文件的哈希保护还原操作。`--restore` 先核对 `original.ini.pslink.json` 中的相对路径、字节数和 SHA-256。当前版本也会保留一份备份。

```powershell
$current = (Get-FileHash .\demo-v2.ini -Algorithm SHA256).Hash
.\pslink.exe push original.ini demo.ini --restore --replace-text $current --backup before-restore.ini --dry-run
.\pslink.exe push original.ini demo.ini --restore --replace-text $current --backup before-restore.ini
.\pslink.exe verify original.ini demo.ini
```

如果远端目标已经不存在，可执行 `push original.ini demo.ini --restore --dry-run`，确认后去掉 `--dry-run`。备份清单不包含主机地址或绝对工作目录，请在还原前核对 `status` 中的主机和工作区。

## 边界和故障处理

- 文件服务使用 HTTP 明文通信，仅用于受信任的局域网。本工具只接受私网或回环 IPv4，默认端口为 `8888`。它不使用代理、不跟随重定向、不自动启动服务。
- 写入仅对已验证的 WFM v1.18 开放。请把 `--root` 设为 `/data` 下的单独目录，避免其他客户端同时写同一目标。程序拒绝穿过符号链接，拒绝向常见存档目录和 `.sav` 文件写入。它无法识别所有游戏的存档格式。
- `--replace-text` 仅支持不超过 1 MiB、无 NUL 的 UTF-8 文件，扩展名为 `ini`、`cfg`、`txt`、`json`、`yaml`、`yml`、`conf` 或 `xml`。保持新旧文件的 BOM 和换行风格一致。二进制文件需使用新文件名。
- 单次处理一个文件。遇到任务占用时等待该任务结束再操作。传输中断后，先运行 `ls` 和 `verify`。看到 `pslink-*.part` 时核实文件归属，程序不会自动删除它或重试写入。
- 加上 `--json` 可以读取结构化结果。脚本应先检查退出码和 `ok`，再使用 `result`。退出码为 `7` 时提交结果未知，先核实远程内容。

| 退出码 | 含义 |
| --- | --- |
| 0 | 操作成功，包括预览和无需修改 |
| 2 | 参数、路径或文件格式无效 |
| 3 | 文件服务不可达或超时 |
| 4 | 冲突、任务占用或文件状态变化 |
| 5 | 内容或长度不一致 |
| 6 | 服务错误、响应不符合预期或版本未验证 |
| 7 | 无法确定写入结果 |
| 8 | 本地文件操作失败 |

## 从源码构建

使用 Rust 1.90 或更新版本，在仓库根目录执行以下命令。Windows 单文件打包需要 Python 3.10+ 和 x64 MSVC 工具链。

```powershell
cargo test --workspace --locked
cargo build --release --locked
python tools/package.py
```

普通构建的命令行位于 `target/release/`，Windows 打包输出位于 `dist/`。参见[设计与验收标准](docs/design.md)、[实机测试报告](docs/verification-v0.1.0.md)和[贡献流程](CONTRIBUTING.md)。
