# PS5 Link

PS5 Link 让 AI 在局域网里管理自己的 PS5。v0.5.5 由 PS5 上的一个应用和一份跨平台 Skill 组成。Windows 和 P330 使用相同的三个文件，只需要给 AI 一个 `IP:端口`。不需要 PS5Upload、额外的桌面客户端、常驻代理或 MCP 服务。

> **v0.5.5 的变更命令立即执行。** 新版 Skill 可连接 0.5.2、0.5.3 和明确声明兼容协议的主机。旧 Skill 仍会严格匹配版本，升级主机前请先更新调用端。普通游戏数据上传遇到同名文件会自动备份并替换。只想新建时请加 `--new-only`。见[本版验证记录](docs/verification-v0.5.5.md)和[上版真机记录](docs/verification-v0.5.4.md)。

## 运行条件

- Windows 或 Linux 上的 AI 运行环境可以调用 Python 3.10 及以上版本。常规操作和已转换图片仅需 Python 标准库。可选的本地图片转换需要 Pillow，编码 PS5 的 4K 背景和启动图还需要 ispc_texcomp。
- PS5 Link 已经在目标主机运行，并将调用端的局域网 IPv4 列入许可名单。默认端口为 `9230`，可以在主机上修改。
- 游戏列表、启停前的安装核实和安装任务依赖主机本地的 ShadowMount+。应用管理依赖主机本地的 Payload Manager。Skill 仅访问 PS5 Link。原有服务的开放端口和网络配置保持原样。
- 只用于可信内网。连接使用明文 HTTP，来源 IP 许可无法替代身份认证或通信加密。不要映射到公网。

## 第一次使用

把 `PS5-Link-Skill-v0.5.5.zip` 中的 `ps5-link` 整个目录放入 AI 已使用的技能目录。仓库内对应 [skills/ps5-link](skills/ps5-link/SKILL.md)。主机程序和开发工具都不需要复制到电脑的技能目录。

```text
ps5-link/
├── SKILL.md
├── agents/openai.yaml
└── scripts/ps5_link.py
```

向 AI 提供地址后，可以直接说以下几句话。

- “用 PS5 Link 看看主机上正在运行哪个游戏。”
- “列出已安装的游戏，找到我指定的标题，直接启动。”
- “检查刚才的存档备份能不能通过校验。”

在 Skill 目录中也能手动核对连接。把占位地址换成实际的内网地址。Linux 使用 `python3`。

```powershell
python -X utf8 scripts/ps5_link.py --ps5 "IP:端口" check
python -X utf8 scripts/ps5_link.py --ps5 "IP:端口" game status
```

也可用当前进程的 `PS5_LINK` 环境变量保存地址。`check` 只读取依赖状态、前台状态、还原保护记录和各类列表。结果不包含游戏名、地址和档案标记。若返回 `simulation: true`，当前连接的是测试服务。连接失败时用 `health` 单独核对版本，用 `services` 检查主机本地依赖。

若 `check` 返回 `unreachable`，请查看 `operation` 和 `reason`。例如，`health` 阶段的 `refused` 表示指定端口拒绝连接，此时尚未取得服务版本。超时为 `timeout`，连接中断为 `disconnected`，其他网络错误为 `network`。以上结果不能单独证明设备关机或应用未安装。

## 功能与限制

| 范围 | 支持的操作 | 保护措施 |
| --- | --- | --- |
| 游戏 | 列表、当前实例、按 Title ID 启动和关闭 | 仅接受已安装的 CUSA 或 PPSA 记录，关闭时再次核对实例编号 |
| 安装包 | 安装、查任务、卸载 | 仅安装主机本地登记并校验通过的包。只卸载游戏库允许移除的未挂载包，不清除源文件 |
| 普通应用 | 列表、安装、启动、卸载和启动顺序 | 支持随包示例及主机登记的单文件普通应用。保留系统项、延时项和全局开关 |
| 外观 | 名称、图标、选中背景、启动图、备份与还原 | 只替换目标游戏已存在的独立文件。修改前要求前台空闲且目标未挂载 |
| 存档 | 列表、同机快照、导出、校验、还原和中断恢复 | 仅支持同一档案、标题和文件布局。还原前自动生成安全快照 |
| 文件 | 传入、取回、目录导出、列出和校验 | 工作区默认新建。支持按游戏读取日志、传输普通数据和备份后替换配置 |

所有变更命令均直接执行。不要用变更命令测试连接。收到 `uncertain` 时先回查，避免重复写入。

用 `game status --title ID` 可查指定标题。如果另一个游戏在前台，会返回 `other_foreground: true`，同时隐藏该实例编号。

**关闭游戏前请先保存进度。** 检查到前台实例只能说明系统识别到该应用。即使没有进行游戏操作，游戏启动或退出时也可能写入存档。快照保存在同一台主机，无法防范整盘丢失。校验通过只能确认文件一致，游戏内读档仍需单独验证。

## 导出到电脑

`game export 标题 新文件.zip` 将标题下可访问的普通游戏数据目录按原结构导出，可用 `--root` 选择单个位置。该范围不含系统安装区。用 `save backups --title 标题` 查询已有快照，再用 `save export 快照编号 新文件.zip` 单独导出存档。两个命令都在当前电脑写入文件，校验后发布，不覆盖已有 ZIP。见 [导出说明](skills/ps5-link/SKILL.md#导出游戏目录和存档到电脑)。

## 写入回执与错误定位

连接中断时，Skill 自动向支持回执查询的主机取回原结果。`receipt_recovered` 为真表示通过查询找回，版本切换还会核对目标快照。找不到回执时仍返回 `uncertain`，不会自动重复提交。

整组切换失败时，查看 `failed_path`、`phase` 和系统返回的 `errno`。`rolled_back` 表示原件是否已经恢复，`parent_restored` 表示发生临时变更的父目录是否已恢复。`rollback_error` 记录回退时遇到的首个问题。

## 续传与日志快照

上传中断后，在同一来源地址重新执行相同的 `file put`。主机根据目标、大小、摘要及上传选项匹配任务，客户端校验已传部分后从中断位置继续。`resumed_bytes` 显示复用的字节数。`file upload-status` 查看当前进度。要改传其他文件，用 `file cancel 原远程路径` 立即释放本机任务。服务重启或任务空闲超过 300 秒后需要从头传。若最后一次提交回执丢失，先用 `file verify` 检查目标。

`file get /data/示例/run.log 本地新文件.log --snapshot` 只取请求开始时已有的字节，保留原始编码和末尾未写完的行。下载过程中可继续追加。若轮转导致文件身份变化、读取不完整或摘要不匹配，客户端丢弃临时副本。普通下载仍校验完整源文件。

## 自定义数据目录

可直接用 `file list /data/savagewind` 浏览，`game logs --dir /data/savagewind` 查日志，`file export /data/savagewind 本地新文件.zip` 导出。支持普通数据目录和已挂载的 `/mnt/usb数字` 存储，目录名不限标题格式。无需切换服务。目录列表自动分页，递归清单按实际条目分配。

## 直接执行常用操作

`check` 用于综合诊断，可直接执行单项命令。`game close 标题` 自动核对当前实例。`save recover` 自动读取中断还原的保护记录。`appearance restore 标题` 自动选择该标题的中断记录或唯一备份。`payload enable` 支持调整已有启动项，`payload uninstall` 一并清理该普通应用的自启动项。

## 删除、移动和改名

`file move 源路径 完整目标路径` 支持文件和整目录移动，同一目录下使用新名称即可改名。目标父目录须存在，跨卷或同名时会停止。

`file delete 路径` 删除单个文件或空目录。只有显式使用 `file delete 目录 -R` 才会删除整个目录及其内容。**删除命令立即生效，无确认步骤和回收站。** 请勿用删除命令试探目标是否存在。 不支持删除或移动整个游戏根目录。

## 上传时设置文件权限

`file put 游戏配置 本地文件` 会新建文件，或自动备份并替换同名配置。`--new-only` 限定只新建，`--replace` 限定只替换，还可附加旧文件 SHA-256。工作区默认只新建，替换 `eboot.bin` 须指定 `--replace`。主程序变更和版本切换只要求目标游戏退出。若有游戏运行而无法识别主程序所属游戏，操作会停止。用 `--mode 0644` 指定权限，省略时新文件默认 0600，替换继承原权限。上传、移动、删除、版本切换与回滚都按进程身份处理直接父目录。需要补权限时只调整对应的属主、组或其他用户权限位，随后核对同一目录并恢复。系统拒绝变更时会停止。

## 文件和目录权限

`file stat 路径` 查看权限，`file chmod 路径 0755` 只改指定项。需要递归时，用 `file chmod 目录 0755 -R --file-mode 0644` 分别设置目录和文件。省略文件模式时全部使用同一模式。递归时先完整枚举再执行。

## 反复编译测试

用 `build switch 清单.json` 应用一组文件，用 `build verify 快照ID` 核实内容与权限。测试效果不符合预期时，`build rollback 快照ID` 可以恢复原件。以后用 `build use 快照ID` 从主机缓存再切回来。切换失败时自动尝试回退，中断后用 `build recover` 核对恢复。详见 [清单示例](skills/ps5-link/SKILL.md#切换测试版本)。

`game follow 文件名` 返回日志行和游标，下一次带 `--cursor 游标` 可跨一次轮转续读。旧文件已丢失时会报告 gap。

## 游戏日志和配置

同一地址下，依次执行 `game data`、`game logs`、`game log 文件名 --lines 40`。默认使用运行中的游戏，也可指定 `--title ID` 或 `--dir 数据目录`。用 `file get 绝对路径 本地新文件` 读配置。写入普通游戏数据用 `file put 绝对路径 本地文件`。范围和恢复流程见 [Skill](skills/ps5-link/SKILL.md)。

## 当前界面

`screen status` 在同一端口报告运行中游戏的标题、名称、实例号，以及当前焦点应用。PS5 主界面可以与仍在运行的游戏同时存在。焦点切换中或系统查询失败时返回 `unknown`。这项查询不会生成截图、操作控制器或读取相册。

## 外观与普通应用

先用 `appearance inspect ID` 检查实际文件。名称与三张图片独立修改，每次变更都产生可回退的快照。文件校验通过后还需从 PS5 桌面和启动画面确认效果。此版本不会重新注册标题、改写系统数据库或重打包 PKG。对于没有独立文件的游戏，相关操作会停止。

| 需求 | 命令示例（使用自己的标题编号和文件） |
| --- | --- |
| 修改简体中文名称 | `appearance rename PPSA12345 "新名称" --language zh-Hans` |
| 更换图标 | `appearance image PPSA12345 icon icon.png` |
| 更换选中时背景 | `appearance image PPSA12345 cover cover.jpg` |
| 更换启动图 | `appearance image PPSA12345 splash splash.jpg` |
| 查备份与还原 | `appearance backups PPSA12345` 和 `appearance restore PPSA12345 快照号` |

普通应用需要由机主在主机本地登记模块名、文件名及文件摘要。安装后不会自动运行或加入启动项。自动启动支持加入、移除、在普通应用之前或之后插入、在同一段内按序号移动。使用前参阅 [Skill 命令和限制](skills/ps5-link/SKILL.md)。

## 开发与验证

参见[架构和构建](docs/design.md)、[测试矩阵](docs/verification-v0.5.5.md)和[贡献流程](CONTRIBUTING.md)。源仓库的 `docs/v0.1.0.md` 保留了旧版 Rust 文件工具说明。v0.5.5 的 Skill 不依赖该工具。
