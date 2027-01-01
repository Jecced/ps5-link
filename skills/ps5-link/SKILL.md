---
name: ps5-link
description: 通过局域网 PS5 Link 管理 PS5 游戏、文件、日志、存档、外观、测试构建、普通应用和自启动。
---

# PS5 Link

在本目录运行 `python -X utf8 scripts/ps5_link.py --ps5 IP:端口 命令`。Linux 用 `python3`。设置 `PS5_LINK` 后可省略地址。参数查子命令 `--help`。

明确的操作直接执行并核对回执，无需二次确认或全局预检。`check` 用于诊断。`simulation` 表示模拟环境。`accepted` 只代表受理。响应丢失时自动查回执。仍返回 `uncertain` 时核对目标，避免重复写入。只连接指定的 PS5 Link。

## 文件和日志

普通数据用绝对路径，如 `/data/savagewind`。无须游戏编号。单个文件名指工作区。

- `file list 目录` 列出内容，`file stat 路径` 查权限，`file info 文件` 查摘要。
- `file put 远程路径 本地文件 [--mode 0644]` 新建或备份后替换普通数据。只新建加 `--new-only`，只替换加 `--replace [旧摘要]`。工作区只新建。替换 `eboot.bin` 加 `--replace`。只需目标游戏退出，其他游戏可继续运行。
- 上传中断后在原客户端重跑相同的 `file put`，`resumed_bytes` 为复用字节数。`file upload-status` 查进度，`file cancel 远程路径` 立即取消本机任务。
- `file get 远程路径 本地新文件` 下载。持续追加的日志加 `--snapshot` 固定起始长度。`file verify 远程路径 本地文件` 校验当前完整文件。
- `file move 源 目标` 同卷移动或改名，`file delete 路径` 永久删除，`file chmod 路径 0755` 改权限。递归删除或改权限加 `-R`。
- `file tail 路径 --lines 60` 读末尾。`file follow 路径` 续读时传 `--cursor 上次游标`，`gap` 表示可能缺行。
- `game data`、`game logs`、`game log 文件名`、`game follow 文件名` 默认查运行中的游戏，可用 `--dir /data/savagewind` 或 `--title ID` 指定目标。

## 游戏与应用

- `screen status` 查运行实例和屏幕焦点。`running` 与 `screen` 分开判断，无法据此得知画面内容。
- `game list` 查 ID。`game launch ID` 启动，`game close ID` 关闭，`game uninstall ID` 卸载。已登记的包先传到工作区 `ID.pkg`，再用 `game install ID --wait 120`。查进度用 `game job --job 任务号 --title ID`。
- `appearance rename ID 新名称` 改名。`appearance image ID 类型 本地图片` 的 `icon`、`cover`、`splash` 分别对应图标、选中背景、启动图。`appearance restore ID [快照号]` 还原。
- `payload list` 查登记和顺序。`payload install|launch|uninstall 模块` 管理普通应用。`payload enable|disable 模块` 管理自启动，`payload move 模块 --before 另一模块` 排序。卸载自动移除对应启动项。
- `exit` 停止 PS5 Link 自身。

## 导出游戏目录和存档到电脑

`file export 目录`、`game export ID`、`save export 快照号` 后接本地新 ZIP 路径。
游戏退出后可用 `save backup ID` 创建快照。`save backups` 列表，`save restore 快照号` 还原，`save recover` 恢复中断的还原。

## 切换测试版本

`build switch 清单.json` 切换，`build list` 查快照，`build verify|use|rollback 快照号` 校验、复用或回退，`build recover` 恢复中断的切换。失败时检查 `failed_path`、`phase`、`errno` 和 `rolled_back`。

```json
{"title":"PPSA12345","root":"data","label":"test","files":[{"local":"out/test.bin","path":"test.bin","mode":"0644"}]}
```
