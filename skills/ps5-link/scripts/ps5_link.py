#!/usr/bin/env python3
"""PS5 Link 单端口 Skill。仅使用 Python 标准库，所有结果为 UTF-8 JSON。"""
from __future__ import annotations

import argparse
import hashlib
import http.client
import ipaddress
import json
import os
from pathlib import Path
import re
import secrets
import sys
import shutil
import unicodedata
import zipfile
import tempfile
import time

LIMIT = 8 * 1024 * 1024
CHUNK = 262144
# 写操作一旦发出，连接异常时先回查，不能自动重发。
WRITES = frozenset("""
    game/launch game/close package/install package/uninstall
    payload/install payload/uninstall payload/launch payload/enable payload/disable payload/move
    save/backup save/restore save/recover
    file/begin file/part file/commit file/cancel file/delete file/move file/chmod
    build/switch build/use build/rollback build/recover
    appearance/rename appearance/image appearance/restore exit
""".split())
ALLOWED = tuple(map(ipaddress.ip_network, ("10.0.0.0/8", "172.16.0.0/12", "192.168.0.0/16", "127.0.0.0/8")))
TITLE = re.compile(r"(?:CUSA|PPSA)[0-9]{5}")
HASH = re.compile(r"[a-f0-9]{64}")
SNAPSHOT = re.compile(r"[0-9a-f]{32}")


class Failure(Exception):
    def __init__(self, code: str, message: str, detail: dict | None = None):
        super().__init__(message)
        self.data = {"ok": False, "code": code, "message": message}
        if detail:
            self.data.update(detail)


def require(condition, message: str, code: str = "input"):
    if not condition:
        raise Failure(code, message)


def canonical(obj) -> bytes:
    return json.dumps(obj, sort_keys=True, ensure_ascii=False, allow_nan=False, separators=(",", ":")).encode("utf-8")


def sha_file(file: Path) -> tuple[int, str]:
    require(file.is_file() and not file.is_symlink(), "请选择本地普通文件")
    h = hashlib.sha256()
    size = 0
    with file.open("rb") as stream:
        while chunk := stream.read(1024 * 1024):
            h.update(chunk)
            size += len(chunk)
    return size, h.hexdigest()


class Link:
    def __init__(self, address: str, timeout: int = 60):
        require(bool(address), "请给出 --ps5 IP:端口，或设置 PS5_LINK")
        match = re.fullmatch(r"([0-9.]+):([0-9]{1,5})", address)
        require(match, "地址须为 IPv4:端口")
        try:
            ip = ipaddress.IPv4Address(match[1])
        except ValueError as exc:
            raise Failure("input", "无效的 IPv4 地址") from exc
        self.host = str(ip)
        self.port = int(match[2])
        require(any(ip in subnet for subnet in ALLOWED) and 1024 <= self.port <= 65535,
                "只连接指定的局域网或本地回环地址，端口范围为 1024 至 65535")
        require(1 <= timeout <= 1800, "超时须为 1 至 1800 秒")
        self.simulation = False
        self.capabilities = {}
        self.version = None
        self.timeout = timeout
        self.address = f"{self.host}:{self.port}"

    def call(self, operation: str, body: dict | None = None) -> dict:
        feature = {"file/log-snapshot": "log_snapshot", "file/upload-status": "resumable_upload"}.get(operation)
        if feature and self.version is not None:
            require(self.capabilities.get(feature) is True,
                    f"当前主机 {self.version} 未提供 {feature}，请升级主机程序", "version")
        result = self._request(operation, body)
        if (result.get("receipt_recovered") and operation in ("build/switch", "build/use", "build/rollback")
                and result.get("action") != "unchanged"):
            snapshot = result.get("snapshot")
            require(result.get("verified") is True and SNAPSHOT.fullmatch(str(snapshot)),
                    "找回的切换回执不完整", "uncertain")
            try:
                verify = self._request("build/verify", {"snapshot": snapshot})
            except Failure as exc:
                raise Failure("uncertain", "已找回回执，但未能核实目标版本", {"snapshot": snapshot}) from exc
            if (verify.get("verified") is not True or verify.get("snapshot") != snapshot
                    or verify.get("title") != result.get("title")):
                raise Failure("mismatch", "已找回回执，当前文件与该版本不符", {"snapshot": snapshot})
        if operation != "file/list" or not result.get("more") or (body and "offset" in body):
            return result
        tag = result.get("tag")
        require(isinstance(tag, str) and HASH.fullmatch(tag), "缺少目录标记", "service")
        page = result
        offset = 0
        while page.get("more"):
            require(len(page["files"]) + len(page.get("directories", [])) == 1024,
                    "目录分页长度错误", "service")
            offset += 1024
            page = self._request(operation, {**(body or {}), "tag": tag, "offset": offset})
            require(page.get("tag") == tag and page.get("path") == result.get("path")
                    and type(page.get("more")) is bool, "目录分页不一致", "stale")
            result["files"].extend(page["files"])
            if "directories" in result:
                result["directories"].extend(page["directories"])
                result["directory_modes"].update(page["directory_modes"])
        result.pop("more")
        result.pop("tag")
        return result

    def _request(self, operation: str, body: dict | None = None) -> dict:
        data = canonical(body or {})
        require(len(data) <= 530 * 1024, "请求正文过长")
        conn = http.client.HTTPConnection(self.host, self.port, timeout=self.timeout)
        changing = operation in WRITES
        headers = {"X-PSLink": "3", "Content-Type": "application/json",
                   "Connection": "close", "Host": self.address}
        key = None
        if changing and operation not in ("file/part", "exit") and self.capabilities.get("receipts") is True:
            key = secrets.token_hex(16)
            headers["X-PSLink-Request"] = key
        try:
            conn.request("POST", "/v1/" + operation, data, headers)
            resp = conn.getresponse()
            require(resp.status == 200, f"PS5 Link 返回 HTTP {resp.status}", "service")
            raw = resp.read(LIMIT + 1)
            require(len(raw) <= LIMIT, "主机响应过大", "service")
            result = json.loads(raw.decode("utf-8"))
            require(isinstance(result, dict) and type(result.get("ok")) is bool, "主机响应格式错误", "service")
        except (OSError, ValueError, http.client.HTTPException, RecursionError, Failure) as exc:
            if changing:
                conn.close()
                if key:
                    return self._receipt(operation, key)
                raise Failure("uncertain", "未确认写入结果。请先回查，不要自动重试。") from exc
            if isinstance(exc, Failure):
                raise
            # 保留原有网络错误退出码，按失败原因提示。不要输出系统异常中的地址或响应正文。
            if isinstance(exc, ConnectionRefusedError):
                reason, message = "refused", "指定端口拒绝连接。请核对 PS5 Link 是否运行及端口设置。"
            elif isinstance(exc, TimeoutError):
                reason, message = "timeout", "等待主机超时。请核对主机状态及局域网连接。"
            elif isinstance(exc, (ConnectionError, http.client.RemoteDisconnected, http.client.IncompleteRead)):
                reason, message = "disconnected", "连接中断。请核对服务状态和允许的调用设备。"
            elif isinstance(exc, (ValueError, RecursionError, http.client.HTTPException)):
                raise Failure("service", "收到无效的 HTTP 或 JSON 响应。", {"operation": operation}) from exc
            else:
                reason, message = "network", "网络连接失败。请核对主机地址和局域网连接。"
            raise Failure("unreachable", message, {"reason": reason, "operation": operation}) from exc
        finally:
            conn.close()
        return self._checked(result)

    def _receipt(self, operation: str, key: str) -> dict:
        # 仅读取原始回执，不重发写命令。主机串行处理，慢操作结束前可能要多等一次。
        for attempt in range(2):
            try:
                reply = self._request("receipt", {"id": key, "operation": operation})
            except Failure as exc:
                if attempt == 0 and exc.data["code"] == "unreachable":
                    time.sleep(0.2)
                    continue
                raise Failure("uncertain", "写入回执未找回，请核对目标，未重发写入",
                              {"operation": operation, "receipt_error": exc.data["code"]}) from exc
            result = reply.get("result")
            require(reply.get("action") == "receipt" and reply.get("id") == key
                    and reply.get("operation") == operation and isinstance(result, dict)
                    and type(result.get("ok")) is bool, "写入回执不匹配，未重发写入", "uncertain")
            result["receipt_recovered"] = True
            return self._checked(result)

    def _checked(self, result: dict) -> dict:
        if self.simulation:
            result["simulation"] = True
        if not result["ok"]:
            fields = ("result", "backup", "safety_snapshot", "check_before_retry", "restored", "unverified",
                      "removed", "rolled_back", "build_pending", "parent_restored", "parent_path", "parent_mode",
                      "destination_parent_restored", "destination_parent_path", "destination_parent_mode",
                      "autostart_removed", "order_backup", "simulation", "failed_path", "phase", "errno",
                      "rollback_error", "receipt_recovered")
            safe = {k: result[k] for k in fields if k in result}
            raise Failure(str(result.get("code", "service")), str(result.get("message", "请求失败")), safe)
        return result

    def health(self) -> dict:
        result = self.call("health")
        version = result.get("version")
        capabilities = result.get("capabilities", {})
        legacy = version in ("0.5.2", "0.5.3") and "wire" not in result
        negotiated = (type(result.get("wire")) is int and result["wire"] == 3
                      and isinstance(version, str) and re.fullmatch(r"[0-9]+\.[0-9]+\.[0-9]+", version)
                      and isinstance(capabilities, dict))
        require(result.get("service") == "ps5-link" and type(result.get("api")) is int
                and result["api"] == 1 and type(result.get("simulation", False)) is bool
                and result.get("single_endpoint") is True
                and result.get("port") == self.port and (legacy or negotiated),
                "PS5 Link 服务标识或协议不兼容，需要 API 1、传输协议 3", "version")
        self.version = version
        self.capabilities = ({"log_snapshot": version == "0.5.3", "resumable_upload": version == "0.5.3"}
                             if legacy else capabilities)
        self.simulation = result.get("simulation", False)
        return result

    def game_status(self, requested: str | None = None) -> dict:
        status = self.call("game/status")
        active, title, session = status.get("running"), status.get("title"), status.get("session")
        require(type(active) is bool and type(session) is int and isinstance(title, str)
                and ((active and session > 0 and re.fullmatch(r"[A-Z0-9]{9}", title))
                     or (not active and session == 0 and title == "")),
                "当前标题和实例编号不一致，无法确认前台状态", "service")
        if requested is None:
            return status
        matches = active and title == requested
        return {"ok": True, "action": "game/status", "title": requested, "running": matches,
                "session": session if matches else None, "other_foreground": active and not matches,
                "other_running": active and not matches, "screen": status.get("screen","unknown"),
                "home_screen": status.get("home_screen"),
                "focused": status.get("game_focused") if matches else False,
                "simulation": self.simulation}

    def check(self, health: dict) -> dict:
        # 只输出状态和计数，避免把主机地址、游戏名、档案标记和文件名带入验收记录。
        services = self.call("services")
        library = services.get("game_library") is True
        manager = services.get("payload_manager") is True
        state = self.game_status()
        active = state["running"]
        protection = self.call("save/pending")
        pending = protection.get("pending")
        require(type(pending) is bool, "未能核实还原状态", "service")
        report = {"action": "check", "read_only": True, "simulation": self.simulation,
                  "version": health["version"], "single_endpoint": True,
                  "game_library": library, "payload_manager": manager, "game_running": active,
                  "foreground": state.get("game_focused"), "screen": state.get("screen", "unknown"),
                  "home_screen": state.get("home_screen"),
                  "restore_pending": pending, "appearance_pending": health.get("appearance_pending", False)}
        report["build_pending"] = health.get("build_pending", False)
        if report["build_pending"] is not False:
            raise Failure("conflict", "存在未完成的版本切换，请先检查 build list 和 build recover", report)
        if report["appearance_pending"] is not False:
            raise Failure("conflict", "存在未完成的外观变更，请先检查 appearance backups", report)
        if pending or protection.get("invalid_record"):
            report["invalid_record"] = protection.get("invalid_record") is True
            raise Failure("conflict", "存在未确认的还原记录，先检查 save pending", report)
        if not (library and manager):
            raise Failure("service", "部分主机依赖不可用，未继续检查列表", report)
        counts = {}
        for route, key in (("game/list", "games"), ("payload/list", "installed"), ("save/list", "saves"),
                           ("save/backups", "backups"), ("file/list", "files")):
            reply = self.call(route)
            rows = reply.get(key)
            require(reply.get("action") == route and isinstance(rows, list) and all(isinstance(row, dict) for row in rows),
                    f"列表响应无效 {route}", "service")
            counts["applications" if key == "installed" else key] = len(rows)
            if route == "payload/list":
                require(type(reply.get("enabled")) is bool and isinstance(reply.get("order"), list),
                        "未能确认自启动配置", "service")
                if reply.get("catalog_valid") is False:
                    raise Failure("catalog", "本地应用登记清单格式错误", report)
                counts["startup_entries"] = len(reply["order"])
                report["startup_enabled"] = reply["enabled"]
        return {"ok": True, **report, "counts": counts}

    def job_status(self, number: int, title: str | None) -> dict:
        require(number >= 0, "任务编号不能为负数")
        params = {"job": number}
        if title:
            params["title"] = title
        status = self.call("package/status", params)
        job, active, state = status.get("job"), status.get("active"), status.get("state")
        require(type(job) is int and job >= 0 and (not number or job == number)
                and type(active) is bool and isinstance(state, str) and type(status.get("verified")) is bool,
                "安装任务编号或状态异常，请重新核对", "uncertain")
        if number and title and (not active or status.get("title")):
            require(status.get("title") == title, "安装任务与目标标题不符，请核对游戏列表", "uncertain")
        if status["verified"]:
            require(number and title and not active and status.get("registered") is True
                    and state in ("done", "completed", "success"),
                    "无法同时确认任务成功和游戏登记，请核对游戏列表", "uncertain")
        return status

    def log_scope(self, name: str) -> str:
        return hashlib.sha256(canonical([self.address, self.simulation, name])).hexdigest()[:24]

    def log_part(self, path, offset=0, limit=0, identity="", anchor=""):
        reply = self.call("file/read-log", {"name": path, "offset": offset, "limit": limit,
                                            "id": identity, "anchor": anchor})
        require(reply.get("offset") == offset and type(reply.get("bytes")) is int
                and reply["bytes"] >= offset and HASH.fullmatch(str(reply.get("id")))
                and HASH.fullmatch(str(reply.get("anchor")))
                and isinstance(reply.get("data"), str) and re.fullmatch("[0-9a-f]*", reply["data"])
                and len(reply["data"]) == 2 * min(limit, reply["bytes"] - offset),
                "主机日志回执异常", "service")
        return reply

    def follow(self, name: str, cursor: str | None, lines: int = 80) -> dict:
        """从上次交付的字节位置读取，完整行才会推进游标。"""
        require(1 <= lines <= 4000, "行数范围 1 到 4000")
        scope = self.log_scope(name)
        part = self.log_part

        def probe(path):
            try:
                return part(path)
            except Failure as exc:
                if exc.data["code"] == "missing":
                    return None
                raise

        prior = None
        if cursor:
            fields = cursor.split(".")
            require(len(fields) == 4 and fields[0] == scope and HASH.fullmatch(fields[1])
                    and re.fullmatch("[0-9]{1,12}", fields[2]) and HASH.fullmatch(fields[3]),
                    "游标与主机、路径不符或格式错误")
            prior = (fields[1], int(fields[2]), fields[3])
        current = probe(name)
        if current is None:
            require(cursor, "当前日志尚未创建", "missing")
            return {"ok": True, "action": "file/follow", "name": name, "cursor": cursor, "waiting": True,
                    "lines": [], "gap": False, "rotated": False, "more": False, "simulation": self.simulation}
        pieces = [(name, current)]
        start, gap, rotated = 0, False, False
        if prior:
            identity, start, anchor = prior
            if identity != current["id"] or start > current["bytes"]:
                rotated = True
            else:
                try:
                    part(name, start, 0, identity, anchor)
                except Failure as exc:
                    if exc.data["code"] != "stale":
                        raise
                    rotated = True
            if rotated:
                for suffix in (".prev", ".1", ".old"):
                    archived = probe(name + suffix)
                    if not archived or archived["bytes"] < start:
                        continue
                    if identity != archived["id"] and start == 0:
                        continue
                    try:
                        part(name + suffix, start, 0, archived["id"], anchor)
                    except Failure as exc:
                        if exc.data["code"] != "stale":
                            raise
                        continue
                    pieces.insert(0, (name + suffix, archived))
                    break
                else:
                    start, gap = 0, True
        else:
            start = max(0, current["bytes"] - CHUNK)
        rows, more, partial = [], False, False
        for idx, (path, head) in enumerate(pieces):
            closed = idx < len(pieces) - 1
            count = min(CHUNK, head["bytes"] - start)
            block = part(path, start, count, head["id"], prior[2] if prior and idx == 0 and not gap else "")
            data = bytes.fromhex(block["data"])
            if not prior and start and b"\n" in data.rstrip(b"\n"):
                skip = data.index(b"\n") + 1
                start, data = start + skip, data[skip:]
            end = data.rfind(b"\n") + 1
            if closed and start + len(data) == head["bytes"]:
                end = len(data)
            if not end and len(data) == CHUNK:
                end, partial = len(data), True
            parts = data[:end].split(b"\n")
            if parts and parts[-1] == b"":
                parts.pop()
            if prior and len(rows) + len(parts) > lines:
                parts = parts[:lines-len(rows)]
                end = sum(len(x)+1 for x in parts)
                more = True
            start += end
            rows.extend(x.rstrip(b"\r").decode("utf-8", errors="replace") for x in parts)
            more = more or (count == CHUNK and start < head["bytes"] and bool(end or partial))
            if closed and start < head["bytes"]:
                more = True
            if closed and len(rows) == lines and start == head["bytes"]:
                next_cursor = f"{scope}.{current['id']}.0.{current['anchor']}"
                more = bool(current["bytes"])
                break
            if not closed or more:
                if start == block["offset"] + count:
                    edge = block
                else:
                    edge = part(path, start, 0, head["id"])
                    if end >= min(128, start):
                        require(edge["anchor"] == hashlib.sha256(data[max(0, end-128):end]).hexdigest(),
                                "读取时日志已改写，请沿用原游标重试", "stale")
                next_cursor = f"{scope}.{head['id']}.{start}.{edge['anchor']}"
                break
            start = 0
        return {"ok": True, "action": "file/follow", "name": name, "lines": rows[-lines:],
                "cursor": next_cursor, "gap": gap, "rotated": rotated, "more": bool(more),
                "partial": partial, "simulation": self.simulation}

    def watch(self, name: str, cursor: str | None, lines: int, seconds: int) -> dict:
        require(0 <= seconds <= 300, "跟踪时长范围 0 至 300 秒")
        deadline = time.monotonic() + seconds
        rows, gap, rotated, partial = [], False, False, False
        while True:
            for attempt in range(3):
                try:
                    result = self.follow(name, cursor, lines-len(rows))
                    break
                except Failure as exc:
                    if attempt == 2 or exc.data["code"] not in ("stale", "missing"):
                        raise
                    time.sleep(0.08)
            cursor = result["cursor"]
            rows.extend(result["lines"])
            gap |= result["gap"]
            rotated |= result["rotated"]
            partial |= result.get("partial", False)
            if len(rows) >= lines or time.monotonic() >= deadline or gap or partial:
                return {**result, "lines": rows, "gap": gap, "rotated": rotated, "partial": partial}
            if not result["more"]:
                time.sleep(min(0.75, max(0, deadline - time.monotonic())))

    def tail(self, name: str, lines: int) -> dict:
        require(1 <= lines <= 4000, "行数范围 1 到 4000")
        result = self.call("file/tail", {"name": name})
        size, start, data = result.get("bytes"), result.get("offset"), result.pop("data", None)
        require(type(size) is int and type(start) is int and isinstance(data, str)
                and 0 <= start <= size and size - start <= 262144
                and len(data) == 2 * (size - start) and re.fullmatch("[0-9a-f]*", data),
                "日志分段不完整", "service")
        raw = bytes.fromhex(data)
        # 窗口可能落在 UTF-8 字符或一行的中间。单行超长时仍保留可用后缀。
        if start and b"\n" in raw.rstrip(b"\n"):
            raw = raw.split(b"\n", 1)[1]
        rows = raw.decode("utf-8", errors="replace").splitlines()
        return {**result, "name": name, "truncated": bool(start or len(rows) > lines),
                "lines": rows[-lines:]}

    def game_files(self, title: str | None, action: str, name: str = "", lines: int = 80,
                   cursor: str | None = None, seconds: int = 0, directory: str | None = None) -> dict:
        if directory is None:
            if not title:
                title = self.game_status()["title"]
            require(TITLE.fullmatch(title), "没有可识别的运行中游戏，请指定 --title 或 --dir")
            search = [f"{base}/{title}" for base in EXPORT_ROOTS.values()]
        else:
            search = [directory]
        roots = []
        logs = []
        candidates = []
        for root in search:
            try:
                listing = self.call("file/list", {"path": root})
            except Failure as exc:
                if directory is None and exc.data["code"] == "input":
                    continue
                raise
            roots.append(listing)
            if action == "data":
                # 父目录中可见的名称不代表游戏允许枚举其内容。
                status = {}
                for subdir in listing["directories"]:
                    try:
                        sub = self.call("file/list", {"path": root + "/" + subdir})
                    except Failure as exc:
                        if exc.data["code"] not in ("io", "input", "limit"):
                            raise
                        status[subdir] = {"listed": False, "code": exc.data["code"], "message": exc.data["message"]}
                    else:
                        status[subdir] = {"listed": True, "files": len(sub["files"]),
                                          "directories": len(sub["directories"])}
                for subdir, entry in status.items():
                    entry["mode"] = listing.get("directory_modes", {}).get(subdir)
                listing["directory_status"] = status
                continue
            for folder in [root] + [f"{root}/{d}" for d in listing["directories"] if d.lower() in ("logs", "log")]:
                if action == "follow" and cursor and name and "/" not in name:
                    candidate = folder + "/" + name
                    if self.log_scope(candidate) == cursor.partition(".")[0]:
                        candidates.append(candidate)
                files = listing if folder == root else self.call("file/list", {"path": folder})
                for entry in files["files"]:
                    if folder != root or re.search(r"\.log$|\.jsonl$", entry["name"], re.I):
                        logs.append({**entry, "path": folder + "/" + entry["name"]})
        require(roots, "未发现该标题可用的普通数据目录，无法判断游戏是否产生日志", "missing")
        if action in ("log", "follow"):
            matches = [row["path"] for row in logs if row["name"] == name]
            if action == "follow" and cursor:
                matches = candidates
            require(len(matches) == 1, "请用 game logs 核对文件名，重名时用 file tail 指定完整路径")
            if action == "follow":
                return {**self.watch(matches[0], cursor, lines, seconds), "title": title, "action": "game/follow"}
            return {**self.tail(matches[0], lines), "title": title, "action": "game/log"}
        return {"ok": True, "action": "game/" + action, "title": title, "simulation": self.simulation,
                **({"roots": roots} if action == "data" else {"files": logs})}

    def cancel_upload(self, name: str) -> dict:
        status = self.call("file/upload-status")
        if status.get("active") is False:
            return {"ok": True, "action": "unchanged", "simulation": self.simulation}
        require(status.get("owned") is True and status.get("name") == name
                and HASH.fullmatch(str(status.get("task"))) and type(status.get("offset")) is int,
                "未找到本机对应路径的上传任务", "conflict")
        return self.call("file/cancel", {key: status[key] for key in ("name", "task", "offset")})

    def upload_part(self, token: str, offset: int, data: bytes) -> int:
        params = {"upload": token, "offset": offset, "data": data.hex()}
        end = offset + len(data)
        try:
            reply = self.call("file/part", params)
        except Failure as exc:
            if exc.data["code"] != "uncertain" or self.version == "0.5.2":
                raise
            # 回执丢失时，先核对原任务和实际写入位置。绝不重试提交。
            status = self.call("file/upload-status")
            if (status.get("task") != hashlib.sha256(token.encode("ascii")).hexdigest()
                    or status.get("owned") is not True or status.get("offset") not in (offset, end)):
                raise
            if status["offset"] == end:
                return end
            reply = self.call("file/part", params)
        require(reply.get("offset") == end, "远程暂存位置不一致", "mismatch")
        return end

    def push(self, file: Path, name: str, previous: str | bool | None = None,
             mode: str | None = None, *, upsert: bool = False, source_sha: str | None = None) -> dict:
        size, digest = sha_file(file)
        require(source_sha is None or digest == source_sha, "暂存前构建已变化", "stale")
        params = {"name": name, "bytes": size, "sha256": digest}
        if mode is not None:
            require(isinstance(mode, str) and re.fullmatch(r"0?[0-7]{3}", mode), "需要八进制文件权限")
            params["mode"] = mode.zfill(4)
        if previous is not None:
            require(name.startswith("/"), "替换仅适用于游戏数据")
            if previous is True:
                params["replace"] = True
            else:
                require(HASH.fullmatch(previous), "原文件摘要无效")
                params["previous"] = previous
        if upsert:
            params["upsert"] = True
        start = self.call("file/begin", params)
        upload = start.get("upload", "")
        require(isinstance(upload, str) and SNAPSHOT.fullmatch(upload) and start.get("chunk") == CHUNK,
                "未取得有效的上传回执", "service")
        offset = resumed = start.get("offset", 0 if self.version == "0.5.2" else None)
        try:
            require(type(offset) is int and 0 <= offset <= size, "恢复位置无效", "mismatch")
            with file.open("rb") as stream:
                if offset:
                    prefix = hashlib.sha256()
                    left = offset
                    while left:
                        data = stream.read(min(left, CHUNK))
                        require(data, "本地文件已缩短", "mismatch")
                        prefix.update(data)
                        left -= len(data)
                    require(prefix.hexdigest() == start.get("prefix_sha256"),
                            "暂存内容与本地前缀不一致，未发布", "mismatch")
                while data := stream.read(CHUNK):
                    offset = self.upload_part(upload, offset, data)
            require(offset == size and sha_file(file) == (size, digest), "传输期间本地文件发生变化", "mismatch")
        except Failure as exc:
            if exc.data["code"] == "mismatch":
                try:
                    self.call("file/cancel", {"upload": upload})
                except Failure:
                    pass
            raise
        done = self.call("file/commit", {"upload": upload})
        require((done.get("bytes"), done.get("sha256")) == (size, digest), "远端校验不一致", "mismatch")
        target = params.get("mode", done.get("previous_mode") if previous or (upsert and "backup" in done) else "0600")
        require(isinstance(target, str) and re.fullmatch(r"0[0-7]{3}", target)
                and done.get("mode") == target and done.get("name") == name,
                "上传权限回执与目标不一致，请用 file stat 回查", "uncertain")
        return {**done, "action": "file/put", "verified": True, "resumed_bytes": resumed}

    def pull(self, name: str, path: Path, snapshot: bool = False) -> dict:
        require(not path.exists() and not path.is_symlink() and path.parent.is_dir(), "请指定现有目录内的新文件名")
        info = self.call("file/log-snapshot" if snapshot else "file/info", {"name": name})
        if snapshot:
            require(info.get("name") == name and HASH.fullmatch(str(info.get("id"))),
                    "日志快照回执无效", "service")
        size = info.get("bytes")
        require(type(size) is int and 0 <= size <= 256 * 1024**3, "无效的文件长度", "service")
        require(isinstance(info.get("sha256"), str) and HASH.fullmatch(info["sha256"]),
                "远程文件摘要无效", "service")
        offset = 0
        stage = tempfile.NamedTemporaryFile(dir=path.parent, delete=False)
        temporary = Path(stage.name)
        try:
            with stage:
                while offset < size:
                    if snapshot:
                        result = self.log_part(name, offset, min(CHUNK, size-offset), info["id"])
                        require(result["id"] == info["id"] and result["bytes"] >= size,
                                "日志已轮转或截断", "stale")
                    else:
                        result = self.call("file/get", {"name": name, "offset": offset})
                    data = bytes.fromhex(result.get("data", ""))
                    require(result.get("offset") == offset and 0 < len(data) <= min(CHUNK, size-offset),
                            "下载中断或分段位置不一致", "mismatch")
                    stage.write(data)
                    offset += len(data)
                stage.flush()
                os.fsync(stage.fileno())
            require(sha_file(temporary) == (size, info["sha256"])
                    and (snapshot or self.call("file/info", {"name": name}) == info),
                    "下载期间源文件发生变化，未发布副本", "mismatch")
            os.link(temporary, path)
        finally:
            temporary.unlink(missing_ok=True)
        return {**info, "action": "file/get", "verified": True, "snapshot": snapshot}


EXPORT_ROOTS = {"homebrew": "/data/homebrew", "games": "/data/games", "data": "/data"}


def export_name(value: str) -> str:
    # 拒绝可能在 Windows 上被重定向、截短或合并的名称。
    require(isinstance(value, str) and value and not value.endswith((" ", "."))
            and len(value.encode("utf-8")) <= 255 and not re.search(r'[\x00-\x1f\x7f/\\:*?"<>|]', value)
            and not re.fullmatch(r"CON|PRN|AUX|NUL|(?:COM|LPT)[1-9¹²³]", value.split(".")[0].rstrip(), re.I),
            "条目名称不能安全地跨平台保存，未跳过该条目", "conflict")
    return value


def data_directory(value: str) -> str:
    value = value.rstrip("/")
    if not value.startswith("/") or any(p in ("", ".", "..") for p in value[1:].split("/")):
        raise argparse.ArgumentTypeError("请指定完整的数据目录绝对路径")
    return value


def game_inventory(client: Link, title: str | None, root: str) -> dict:
    if title is None:
        for part in root[1:].split("/"):
            export_name(part)
        return directory_inventory(client, [root])

    roots = client.call("file/export-roots", {"title": title, "root": root})["roots"]
    require(isinstance(roots, list) and roots and len(set(roots)) == len(roots)
            and all(k in EXPORT_ROOTS and root in (k, "all") for k in roots), "导出范围异常", "service")
    return directory_inventory(client, [f"{EXPORT_ROOTS[k]}/{title}" for k in roots])


def directory_inventory(client: Link, folders: list[str]) -> dict:
    tree = {}
    for folder in folders:
        offset, tag = 0, ""
        while True:
            page = client.call("file/export-list", {"path": folder, "tag": tag, "offset": offset})
            rows = page["entries"]
            require(isinstance(rows, list) and len(rows) <= 1024 and type(page["more"]) is bool
                    and (not page["more"] or len(rows) == 1024), "导出分页异常", "service")
            directory = {"kind": "dir", "mode": page["mode"], "tag": page["tag"]}
            require(HASH.fullmatch(directory["tag"]) and re.fullmatch("[0-7]{4}", directory["mode"])
                    and tree.get(folder, directory) == directory, "导出期间目录发生变化", "stale")
            tree[folder] = directory
            tag = page["tag"]
            for item in rows:
                path = folder + "/" + export_name(item["name"])
                require(len(path.encode("utf-8")) < 510 and path not in tree
                        and HASH.fullmatch(item["tag"]) and re.fullmatch("[0-7]{4}", item["mode"]),
                        "导出目录条目异常或重复", "stale")
                tree[path] = {k: item[k] for k in ("tag", "mode", "kind")}
                if item["kind"] == "dir":
                    folders.append(path)
                else:
                    require(item["kind"] == "file" and type(item["bytes"]) is int
                            and 0 <= item["bytes"] <= 256 * 1024**3, "导出文件长度异常", "service")
                    tree[path]["bytes"] = item["bytes"]
            if not page["more"]:
                break
            offset += len(rows)
    return tree


def snapshot_inventory(client: Link, snapshot: str) -> tuple[dict, dict]:
    result = client.call("save/export", {"snapshot": snapshot})
    meta = result["manifest"]
    rows = result["entries"]
    require(meta["format"] == 2 and meta["snapshot"] == snapshot and TITLE.fullmatch(meta["title"])
            and isinstance(rows, list) and 1 <= len(rows) == meta["files"] <= 128,
            "存档快照标识或数量异常", "mismatch")
    tree, checks = {}, []
    for index, row in enumerate(rows):
        name = export_name(row["name"])
        size, sha = row["bytes"], row["sha256"]
        require(name not in tree and type(size) is int and 0 <= size <= 4 * 1024**3 and HASH.fullmatch(sha),
                "存档条目异常", "mismatch")
        tree[name] = {"kind": "file", "bytes": size, "sha256": sha, "index": index}
        checks.append({"name": name, "bytes": size, "sha256": sha})
    # 与主机 v2 清单的固定字段顺序一致。只导出快照内的原始字节。
    payload = json.dumps(checks, ensure_ascii=False, separators=(",", ":")).encode("utf-8")
    binding = "|".join(["ps5-link-2"] + [str(meta[k]) for k in
                       ("snapshot", "title", "profile", "sha256", "bytes", "files", "created")])
    require(sum(i["bytes"] for i in checks) == meta["bytes"] <= 4 * 1024**3
            and hashlib.sha256(payload).hexdigest() == meta["sha256"]
            and hashlib.sha256(binding.encode("utf-8")).hexdigest() == meta["manifest_sha256"],
            "存档清单摘要不匹配", "mismatch")
    return meta, tree


def stream_export(client: Link, stream, name: str, item: dict, meta: dict | None) -> str:
    if meta:
        route = "save/get"
        params = {"snapshot": meta["snapshot"], "manifest_sha256": meta["manifest_sha256"], "index": item["index"]}
    else:
        route, params = "file/get", {"name": name, "tag": item["tag"]}
    offset, digest = 0, hashlib.sha256()
    while offset < item["bytes"]:
        part = client.call(route, {**params, "offset": offset})
        raw = part["data"]
        require(part["offset"] == offset and isinstance(raw, str) and 0 < len(raw) <= 2*min(CHUNK, item["bytes"]-offset)
                and len(raw) % 2 == 0 and re.fullmatch("[a-f0-9]+", raw), "导出分段异常", "mismatch")
        chunk = bytes.fromhex(raw)
        stream.write(chunk)
        digest.update(chunk)
        offset += len(chunk)
    expected = item if meta else client.call("file/info", {"name": name})
    require(expected["bytes"] == offset and expected["sha256"] == digest.hexdigest(),
            "主机文件与导出内容不一致", "mismatch")
    return digest.hexdigest()


def verify_archive(path: Path, manifest: dict):
    with zipfile.ZipFile(path) as archive:
        entries = manifest["entries"]
        require(archive.namelist() == [e["path"] for e in entries] + ["manifest.json"]
                and archive.read("manifest.json") == canonical(manifest), "本地清单校验失败", "mismatch")
        for entry in entries:
            info = archive.getinfo(entry["path"])
            if info.is_dir():
                require(info.file_size == 0, "空目录记录异常", "mismatch")
                continue
            digest = hashlib.sha256()
            with archive.open(info) as stream:
                while data := stream.read(1024 * 1024):
                    digest.update(data)
            require(info.file_size == entry["bytes"] and digest.hexdigest() == entry["sha256"],
                    "本地副本校验失败", "mismatch")


def export_zip(client: Link, args: argparse.Namespace) -> dict:
    path = args.output
    require(path.suffix.lower() == ".zip" and path.parent.is_dir() and not path.exists() and not path.is_symlink(),
            "请指定已有目录中的全新 .zip 文件名")
    meta = None
    if args.group == "save":
        meta, tree = snapshot_inventory(client, args.snapshot)
        title = meta["title"]
    else:
        title = args.title
        tree = game_inventory(client, title, args.root)
    total = sum(item.get("bytes", 0) for item in tree.values())
    require(shutil.disk_usage(path.parent).free >= total, "本地剩余空间不足", "space")
    paths = [unicodedata.normalize("NFC", name).casefold() for name in tree]
    require(len(paths) == len(set(paths)), "存在跨平台同名条目，未合并或跳过", "conflict")
    entries = []
    manifest = {"format": "ps5-link-export-1", "kind": args.group, "title": title, "entries": entries}
    if meta:
        manifest["snapshot"] = meta
    count = 0
    tmp = tempfile.NamedTemporaryFile(dir=path.parent, delete=False)
    temporary = Path(tmp.name)
    try:
        with tmp:
            with zipfile.ZipFile(tmp, "w", allowZip64=True) as archive:
                for name, item in sorted(tree.items()):
                    is_dir = item["kind"] == "dir"
                    local = ("save/" if meta else "") + name.lstrip("/") + ("/" if is_dir else "")
                    entry = {"path": local, "kind": item["kind"]}
                    if not meta:
                        entry["mode"] = item["mode"]
                    info = zipfile.ZipInfo(local)
                    info.create_system = 3
                    mode = int(item.get("mode", "0600"), 8) & 0o777
                    info.external_attr = ((mode | (0o040000 if is_dir else 0o100000)) << 16) | (16 if is_dir else 0)
                    if is_dir:
                        archive.writestr(info, b"")
                    else:
                        entry["bytes"] = info.file_size = item["bytes"]
                        with archive.open(info, "w", force_zip64=info.file_size >= 2**31) as stream:
                            entry["sha256"] = stream_export(client, stream, name, item, meta)
                        count += 1
                    entries.append(entry)
                # 与数据条目使用相同的固定时间和平台标志，便于跨端直接比对 ZIP。
                record = zipfile.ZipInfo("manifest.json")
                record.create_system = 3
                record.external_attr = 0o100600 << 16
                archive.writestr(record, canonical(manifest))
            tmp.flush()
            os.fsync(tmp.fileno())
        verify_archive(temporary, manifest)
        size, sha = sha_file(temporary)
        if meta:
            verified = client.call("save/verify", {"snapshot": args.snapshot})
            require(verified.get("verified") is True and verified["manifest"] == meta,
                    "导出期间快照已变化", "stale")
        else:
            require(game_inventory(client, title, args.root) == tree, "导出期间目录已变化", "stale")
        # 同目录独占发布。Windows 的 rename 在目标存在时会失败，也适用于不支持硬链接的卷。
        if os.name == "nt":
            temporary.rename(path)
        else:
            os.link(temporary, path)
    except zipfile.BadZipFile as exc:
        raise Failure("mismatch", "导出 ZIP 回读失败") from exc
    finally:
        temporary.unlink(missing_ok=True)
    return {"ok": True, "action": args.group + "/export", "title": title, "verified": True,
            "output": str(path.resolve()), "files": count, "directories": len(tree)-count, "bytes": total,
            "archive_bytes": size, "sha256": sha, "simulation": client.simulation,
            **({"snapshot": meta["snapshot"]} if meta else {"root": args.root})}


def parsed(pattern, description):
    def validate(value):
        if not pattern.fullmatch(value):
            raise argparse.ArgumentTypeError(description)
        return value
    return validate


def build_manifest(source: Path) -> tuple[dict, dict[str, Path]]:
    require(source.is_file() and not source.is_symlink() and source.stat().st_size <= 65536, "需要本地构建清单")
    document = json.loads(source.read_text(encoding="utf-8"))
    require(isinstance(document, dict) and {"title", "label", "files"} <= document.keys()
            and set(document) <= {"title", "label", "files", "root"}
            and document.get("root", "homebrew") in ("data", "homebrew", "games")
            and isinstance(document["title"], str) and TITLE.fullmatch(document["title"])
            and isinstance(document["label"], str) and re.fullmatch(r"[\w.-]{1,48}", document["label"])
            and isinstance(document["files"], list) and 1 <= len(document["files"]) <= 32, "清单格式无效")
    base = source.resolve().parent
    targets, sources, rows = set(), {}, []
    for row in document["files"]:
        require(isinstance(row, dict) and {"local", "path"} <= row.keys()
                and set(row) <= {"local", "path", "mode", "sha256"}, "构建条目格式有误")
        for value in (row["local"], row["path"]):
            require(isinstance(value, str) and len(value.encode("utf-8")) <= 350
                    and not re.search(r"[\\:\x00-\x1f]", value)
                    and all(part not in ("", ".", "..") for part in value.split("/")), "请使用不含上级目录的相对路径")
        target = row["path"]
        require(target.casefold() not in targets, "重复的部署目标")
        targets.add(target.casefold())
        local = base / row["local"]
        require(local.resolve().is_relative_to(base), "源文件超出清单所在目录")
        size, sha = sha_file(local)
        require(row.get("sha256", sha) == sha, "构建产物与指定摘要不符", "mismatch")
        mode = row.get("mode", "")
        require(isinstance(mode, str) and (not mode or re.fullmatch("0?[0-7]{3}", mode)), "文件权限无效")
        sources[sha] = local
        rows.append({"path": target, "sha256": sha, "bytes": size, "mode": mode.zfill(4) if mode else ""})
    return {"root": "homebrew", **document, "files": rows}, sources


def switch_build(client: Link, source: Path) -> dict:
    manifest, sources = build_manifest(source)
    staged = []
    reused = []
    def stage():
        existing = {item["name"] for item in client.call("file/list")["files"]}
        for sha, path in sources.items():
            if client.call("build/cached", {"sha256": sha})["cached"]:
                reused.append(sha)
                continue
            name = "build-" + sha + ".bin"
            if name in existing:
                require(client.call("file/info", {"name": name})["sha256"] == sha,
                        "同名暂存文件内容不一致，未覆盖", "conflict")
                continue
            client.push(path, name, source_sha=sha)
            staged.append((name, sha))
    stage()
    result = client.call("build/switch", manifest)
    if result.get("action") != "unchanged":
        require(result.get("verified") is True and result.get("title") == manifest["title"]
                and SNAPSHOT.fullmatch(str(result.get("snapshot"))), "未核实切换，请检查 build list", "uncertain")
        # 仅清理本次创建、内容未变且已经归档的副本，绝不清理同名既有文件。
        left = []
        for name, sha in staged:
            try:
                if (client.call("build/cached", {"sha256": sha})["cached"]
                        and client.call("file/info", {"name": name})["sha256"] == sha):
                    client.call("file/delete", {"path": name, "recursive": False})
                else:
                    left.append(name)
            except Failure:
                left.append(name)
        result.update(uploaded=len(staged), cached=len(reused), check_staging=left)
    return result


def parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(description="通过单个局域网端口调用 PS5 Link v0.5.5")
    p.add_argument("--ps5", default=os.environ.get("PS5_LINK"), metavar="IP:PORT")
    p.add_argument("--timeout", type=int, default=60)
    groups = p.add_subparsers(dest="group", required=True)
    for name in ("health", "services", "check"):
        groups.add_parser(name)
    groups.add_parser("screen", help="读取主机焦点及仍在运行的游戏").add_subparsers(dest="action", required=True).add_parser("status")
    game = groups.add_parser("game").add_subparsers(dest="action", required=True)
    payload = groups.add_parser("payload").add_subparsers(dest="action", required=True)
    save = groups.add_parser("save").add_subparsers(dest="action", required=True)
    files = groups.add_parser("file").add_subparsers(dest="action", required=True)
    title = parsed(TITLE, "标题示例 PPSA12345")

    export = game.add_parser("export", help="按标题导出普通游戏目录到本地 ZIP")
    export.add_argument("title", type=title)
    export.add_argument("output", type=Path)
    export.add_argument("--root", choices=("all", *EXPORT_ROOTS), default="all")
    export = files.add_parser("export", help="按绝对路径导出目录到本地 ZIP")
    export.add_argument("root", type=data_directory)
    export.add_argument("output", type=Path)
    export.set_defaults(title=None)
    export = save.add_parser("export", help="导出已校验的存档快照到本地 ZIP")
    export.add_argument("snapshot", type=parsed(SNAPSHOT, "需要 32 位存档快照编号"))
    export.add_argument("output", type=Path)

    build = groups.add_parser("build", help="按清单切换和恢复测试版本").add_subparsers(dest="action", required=True)
    build.add_parser("list")
    build.add_parser("switch").add_argument("manifest", type=Path)
    build.add_parser("recover")
    for action in ("verify", "use", "rollback"):
        cmd = build.add_parser(action)
        cmd.add_argument("snapshot", type=parsed(SNAPSHOT, "需要 32 位版本编号"))
    def game_source(cmd):
        source = cmd.add_mutually_exclusive_group()
        source.add_argument("--title", type=title)
        source.add_argument("--dir", type=data_directory, help="直接使用数据目录，不查询当前游戏")

    for group in (game, files):
        cmd = group.add_parser("follow", help="按游标连续读取轮转日志")
        cmd.add_argument("name")
        if group is game:
            game_source(cmd)
        cmd.add_argument("--cursor")
        cmd.add_argument("--lines", type=int, default=80)
        cmd.add_argument("--seconds", type=int, default=0)
    game.add_parser("list").add_argument("--title", type=title)
    game.add_parser("status").add_argument("--title", type=title)
    for action in ("launch", "close", "install", "uninstall"):
        cmd = game.add_parser(action)
        cmd.add_argument("title", type=title)
        if action == "close":
            cmd.add_argument("--session", type=int, help="仅关闭指定实例，默认自动核对当前实例")
        if action == "install":
            cmd.add_argument("--wait", type=int, default=0, metavar="SECONDS")
    job = game.add_parser("job")
    job.add_argument("--job", type=int, default=0)
    job.add_argument("--title", type=title)
    payload.add_parser("list")
    manifest = payload.add_parser("manifest", help="离线生成主机普通应用登记文件，不修改主机")
    manifest.add_argument("--app", nargs=2, metavar=("MODULE", "FILE"), action="append", required=True)
    manifest.add_argument("--output", type=Path, required=True)
    for action in ("install", "uninstall", "enable", "disable", "launch", "move"):
        cmd = payload.add_parser(action)
        cmd.add_argument("module")
        if action in ("enable", "move"):
            where = cmd.add_mutually_exclusive_group(required=action == "move")
            where.add_argument("--before")
            where.add_argument("--after")
            if action == "move":
                where.add_argument("--position", type=int, help="从 1 开始，包含保留项和延时项")
    visual = groups.add_parser("appearance").add_subparsers(dest="action", required=True)
    for action in ("inspect", "rename", "image", "restore", "backups"):
        cmd = visual.add_parser(action)
        cmd.add_argument("title", type=title)
        if action in ("inspect", "backups"):
            continue
        if action == "rename":
            cmd.add_argument("label")
            cmd.add_argument("--language", default="zh-Hans")
        elif action == "image":
            cmd.add_argument("kind", choices=["icon", "cover", "splash"])
            cmd.add_argument("local", type=Path)
        else:
            cmd.add_argument("snapshot", nargs="?", type=parsed(SNAPSHOT, "请输入外观备份编号"))
    prepare = visual.add_parser("prepare", help="只转换本地图片，不连接主机")
    prepare.add_argument("title", type=title)
    prepare.add_argument("kind", choices=["icon", "cover", "splash"])
    prepare.add_argument("local", type=Path)
    prepare.add_argument("output", type=Path)
    for action in ("list", "backups", "backup"):
        cmd = save.add_parser(action)
        if action == "backup":
            cmd.add_argument("title", type=title)
        else:
            cmd.add_argument("--title", type=title)
        cmd.add_argument("--profile", type=parsed(re.compile(r"[a-f0-9]{12}"), "无效档案标记"))
    save.add_parser("pending")
    for action in ("verify", "restore", "recover"):
        cmd = save.add_parser(action)
        cmd.add_argument("snapshot", nargs="?" if action == "recover" else None, type=parsed(SNAPSHOT, "无效快照编号"))
    for action in ("data", "logs", "log"):
        cmd = game.add_parser(action)
        game_source(cmd)
        if action == "log":
            cmd.add_argument("name")
            cmd.add_argument("--lines", type=int, default=80)
    files.add_parser("list").add_argument("path", nargs="?")
    files.add_parser("info").add_argument("name")
    files.add_parser("upload-status", help="查询上传任务和已接收字节数")
    files.add_parser("cancel", help="取消本机指定路径的未完成上传").add_argument("name")
    files.add_parser("stat", help="查看普通文件或游戏数据目录的权限").add_argument("name")
    delete = files.add_parser("delete", help="立即永久删除单个文件或空目录，递归删除须指定 -R")
    delete.add_argument("name")
    delete.add_argument("-R", "--recursive", action="store_true", help="永久删除整个目录及所有子项")
    move = files.add_parser("move", help="同卷移动或改名，目标为完整新路径，禁止覆盖")
    move.add_argument("name")
    move.add_argument("destination")
    chmod = files.add_parser("chmod", help="修改文件或目录权限")
    chmod.add_argument("name")
    chmod.add_argument("mode", type=parsed(re.compile(r"0?[0-7]{3}"), "请提供八进制权限，例如 0755"))
    chmod.add_argument("-R", "--recursive", action="store_true", help="包含目标目录及其全部后代")
    chmod.add_argument("--file-mode", type=parsed(re.compile(r"0?[0-7]{3}"), "文件权限示例 0644"),
                       help="递归时单独指定文件权限，默认与目录相同")
    tail = files.add_parser("tail")
    tail.add_argument("name")
    tail.add_argument("--lines", type=int, default=80)
    for action in ("put", "get", "verify"):
        cmd = files.add_parser(action)
        cmd.add_argument("name")
        cmd.add_argument("local", type=Path)
        if action == "get":
            cmd.add_argument("--snapshot", action="store_true", help="按开始时的长度下载持续追加的日志")
        if action == "put":
            cmd.add_argument("--mode", type=parsed(re.compile(r"0?[0-7]{3}"), "权限示例 0644 或 755"),
                             help="上传后文件的八进制权限。新建默认 0600，替换默认继承原权限")
            policy = cmd.add_mutually_exclusive_group()
            policy.add_argument("--new-only", action="store_true", help="目标存在时保留原文件并报错")
            policy.add_argument("--replace", nargs="?", const=True, metavar="OLD_SHA256",
                             type=parsed(HASH, "需要原文件的 SHA-256"), help="替换并自动备份，可指定旧摘要")
    groups.add_parser("exit")
    return p


def prepare_art(path: Path, title: str, kind: str) -> bytes:
    """离线转换。已按主机规格准备好的文件无需安装图像库。"""
    import io
    import struct
    require(path.is_file() and not path.is_symlink() and 0 < path.stat().st_size <= 64 << 20,
            "请选择不超过 64 MiB 的普通图片文件")
    source = path.read_bytes()
    dds = title.startswith("PPSA") and kind != "icon"
    w, h = (512, 512) if kind == "icon" else ((3840, 2160) if dds else (1920, 1080))
    if source.startswith(b"DDS "):
        require(dds and len(source) == 148+w*h and source[84:88] == b"DX10"
                and struct.unpack_from("<II", source, 12) == (h, w)
                and struct.unpack_from("<IIII", source, 128) == (98, 3, 0, 1),
                "需要单层 3840×2160 BC7 UNORM DDS")
        return source
    if (not dds and source.startswith(b"\x89PNG\r\n\x1a\n") and source[12:16] == b"IHDR"
            and source[16:24] == struct.pack(">II", w, h) and source[24:26] in (b"\x08\x02", b"\x08\x06")
            and source.endswith(b"\0\0\0\0IEND\xaeB\x60\x82")):
        return source
    try:
        from PIL import Image, ImageOps
    except ImportError as exc:
        raise Failure("dependency", "图片转换需要 Pillow，也可使用已转换的图片") from exc
    try:
        with Image.open(io.BytesIO(source), formats=["PNG", "JPEG", "WEBP"]) as im:
            require(im.width * im.height <= 50000000, "原图尺寸超过 5000 万像素")
            rgba = ImageOps.fit(ImageOps.exif_transpose(im).convert("RGBA"), (w, h), Image.Resampling.LANCZOS)
    except (OSError, Image.DecompressionBombError) as exc:
        raise Failure("input", "图片无法解码或尺寸过大") from exc
    if not dds:
        buf = io.BytesIO()
        clean = Image.frombytes("RGBA", (w, h), rgba.tobytes())
        clean.save(buf, "PNG")
        return buf.getvalue()
    try:
        import ispc_texcomp as bc
    except ImportError as exc:
        raise Failure("dependency", "转换 PS5 背景和启动图需要 ispc_texcomp，可改用预制 BC7 DDS") from exc
    opaque = Image.new("RGBA", (w, h), "black")
    opaque.alpha_composite(rgba)
    data = bc.compress_blocks_bc7(bc.RGBASurface(opaque.tobytes(), w, h), bc.BC7EncSettings.from_profile("fast"))
    require(len(data) == w*h, "压缩输出长度异常", "local")
    header = bytearray(148)
    struct.pack_into("<4s7I", header, 0, b"DDS ", 124, 0x81007, h, w, len(data), 0, 1)
    struct.pack_into("<II4s", header, 76, 32, 4, b"DX10")
    struct.pack_into("<I", header, 108, 0x1000)
    struct.pack_into("<5I", header, 128, 98, 3, 0, 1, 0)
    return bytes(header) + data


def change_image(client: Link, args: argparse.Namespace) -> dict:
    data = prepare_art(args.local, args.title, args.kind)
    key = hashlib.sha256(data).hexdigest()
    name = key + ".psart"
    params = {"title": args.title, "kind": args.kind, "sha256": key, "bytes": len(data)}

    def send():
        # 相同内容的暂存文件可复用。
        files = client.call("file/list")["files"]
        if any(row.get("name") == name for row in files):
            info = client.call("file/info", {"name": name})
            require(info.get("sha256") == key and info.get("bytes") == len(data), "同名暂存文件不匹配", "conflict")
            return
        with tempfile.TemporaryDirectory() as directory:
            tmp = Path(directory) / name
            tmp.write_bytes(data)
            client.push(tmp, name, source_sha=key)

    send()
    return client.call("appearance/image", params)


def app_manifest(args: argparse.Namespace) -> dict:
    reserved = {"system", "elfldr", "kstuff", "shadowmountplus", "nanodns", "ps5upload", "pslink",
                "ps5-account-tools", "ps5-date-time-sync", "pldmgr", "pslinkclock", "pslinkspace"}
    require(len(args.app) <= 32, "最多登记 32 个本地应用")
    apps = []
    files = set()
    for module, path in args.app:
        p = Path(path)
        require(re.fullmatch(r"[a-z0-9_-]{1,63}", module) and module not in reserved,
                "应用名称重复、保留或格式不正确")
        require(re.fullmatch(r"[A-Za-z0-9_-][A-Za-z0-9_.-]{0,90}\.elf", p.name)
                and ".." not in p.name and p.name.lower() not in files, "文件名重复或不受支持")
        size, sha = sha_file(p)
        require(4 <= size <= 1024 * 1024, "单个安装文件上限为 1 MiB")
        with p.open("rb") as source:
            require(source.read(4) == b"\x7fELF", "需要本地 ELF 文件")
        apps.append({"module": module, "filename": p.name, "sha256": sha})
        reserved.add(module)
        files.add(p.name.lower())
    require(not args.output.exists(), "清单已存在，不覆盖原文件")
    with args.output.open("xb") as fp:
        fp.write(canonical({"apps": apps}) + b"\n")
    return {"ok": True, "action": "payload/manifest", "apps": apps, "offline": True}


def run(args: argparse.Namespace) -> dict:
    if args.group == "payload" and args.action == "manifest":
        return app_manifest(args)
    if args.group == "appearance" and args.action == "prepare":
        data = prepare_art(args.local, args.title, args.kind)
        with args.output.open("xb") as fp:
            fp.write(data)
        return {"ok": True, "action": "appearance/prepare", "sha256": hashlib.sha256(data).hexdigest(),
                "bytes": len(data), "kind": args.kind, "title": args.title}
    client = Link(args.ps5, args.timeout)
    health = client.health()
    if args.group == "health":
        return health
    if args.group == "services":
        return client.call("services")
    if args.group == "check":
        return client.check(health)
    if args.group in ("game", "save", "file") and args.action == "export":
        return export_zip(client, args)
    if args.group == "exit":
        return client.call("exit", {})
    group, action = args.group, args.action
    if group == "screen":
        result = client.game_status()
        result["action"] = "screen/status"
        result["simulation"] = client.simulation
        result["game_name"] = None
        if result["running"] and TITLE.fullmatch(result["title"]):
            try:
                games = client.call("game/list", {"title": result["title"]}).get("games")
                if (isinstance(games, list) and len(games)==1 and isinstance(games[0],dict)
                        and games[0].get("title")==result["title"] and isinstance(games[0].get("name"),str)):
                    result["game_name"] = games[0]["name"]
            except Failure:
                pass
        return result
    if group == "appearance" and action == "image":
        return change_image(client, args)
    if group == "game" and action == "status":
        return client.game_status(args.title)
    if group == "build":
        if action == "switch":
            return switch_build(client, args.manifest)
        params = {"snapshot": args.snapshot} if hasattr(args, "snapshot") else {}
        if action in ("list", "verify"):
            result = client.call("build/" + action, params)
            if action == "list":
                result["snapshots"].sort(key=lambda row: row["created"], reverse=True)
            elif result.get("verified") is not True:
                raise Failure("mismatch", "当前文件与该版本不一致", {"result": result})
            return result
        return client.call("build/" + action, params)
    if group == "file" and action == "follow":
        return client.watch(args.name, args.cursor, args.lines, args.seconds)
    if group == "game" and action in ("data", "logs", "log", "follow"):
        return client.game_files(args.title, action, getattr(args, "name", ""), getattr(args, "lines", 80),
                                 getattr(args, "cursor", None), getattr(args, "seconds", 0), args.dir)
    if group == "file":
        if action == "delete":
            result = client.call("file/delete", {"path": args.name, "recursive": args.recursive})
            removed = result.get("removed")
            require(result.get("action") == "file/delete" and result.get("verified") is True
                    and result.get("name") == args.name and result.get("recursive") is args.recursive
                    and result.get("permanent") is True and type(removed) is int and removed > 0
                    and (args.recursive or removed == 1),
                    "删除结果未核实，请回查路径，不要自动重试", "uncertain")
            return result
        if action == "move":
            params = {"name": args.name, "destination": args.destination}
            result = client.call("file/move", params)
            require(result.get("action") == "file/move" and result.get("verified") is True
                    and result.get("source") == args.name and result.get("destination") == args.destination,
                    "未核实操作结果，请回查路径", "uncertain")
            return result
        if action == "stat":
            return client.call("file/stat", {"name": args.name})
        if action == "chmod":
            mode = args.mode.zfill(4)
            require(args.file_mode is None or args.recursive, "--file-mode 只适用于递归修改")
            params = {"name": args.name, "mode": mode, "recursive": args.recursive}
            if args.file_mode:
                params["file_mode"] = args.file_mode.zfill(4)
            result = client.call("file/chmod", params)
            require(result.get("name") == args.name and result.get("mode") == mode
                    and result.get("recursive") is args.recursive
                    and (not args.recursive or result.get("file_mode") == params.get("file_mode", mode))
                    and (result.get("action") == "unchanged" or result.get("verified") is True),
                    "未核实权限变更，请用 file stat 回查", "uncertain")
            return result
        if action == "list":
            return client.call("file/list", {} if args.path is None else {"path": args.path})
        if action == "info":
            return client.call("file/info", {"name": args.name})
        if action == "tail":
            return client.tail(args.name, args.lines)
        if action == "put":
            upsert = (not args.new_only and args.replace is None and args.name.startswith("/")
                      and args.name.rsplit("/", 1)[-1].lower() != "eboot.bin")
            return client.push(args.local, args.name, args.replace, args.mode, upsert=upsert)
        if action == "upload-status":
            result = client.call("file/upload-status")
            result.pop("task", None)
            return result
        if action == "cancel":
            return client.cancel_upload(args.name)
        if action == "get":
            return client.pull(args.name, args.local, args.snapshot)
        info = client.call("file/info", {"name": args.name})
        require(sha_file(args.local) == (info.get("bytes"), info.get("sha256")), "文件校验不一致", "mismatch")
        return {**info, "action": "file/verify", "verified": True}

    params = {k: v for k, v in vars(args).items()
              if k in ("title", "profile", "before", "after", "position", "kind", "label", "language", "session", "snapshot", "module", "job") and v is not None}
    route = f"{group}/{action}"
    if group == "game":
        if action in ("install", "uninstall"):
            route = f"package/{action}"
        elif action == "job":
            return client.job_status(args.job, args.title)
    if route == "appearance/restore" and args.snapshot is None:
        history = client.call("appearance/backups", {"title": args.title})
        rows = history.get("backups")
        require(isinstance(rows, list), "外观备份列表无效", "service")
        if "pending" in history:
            require(history.get("pending_title") == args.title, "待恢复记录与目标游戏不匹配", "conflict")
            key = history["pending"]
        else:
            require(len(rows) == 1 and isinstance(rows[0], dict), "没有唯一外观备份，请指定快照号", "conflict")
            key = rows[0].get("snapshot")
        require(isinstance(key, str) and SNAPSHOT.fullmatch(key), "外观备份记录无效", "conflict")
        params["snapshot"] = key
    wait = getattr(args, "wait", 0)
    require(0 <= wait <= 3600, "--wait 须为 0 至 3600 秒")
    result = client.call(route, params)
    if result.get("action") == "unchanged":
        return result
    if route in ("game/launch", "game/close"):
        try:
            check = client.game_status()
        except Failure as exc:
            raise Failure("uncertain", "已提交游戏操作，未能再次核对。先查询 game status。") from exc
        if route == "game/launch":
            ok = check.get("title") == args.title and check.get("running") and check.get("session") == result.get("session")
        else:
            ok = check.get("running") is False and result.get("closed") == args.title
        require(ok, "前台状态再次核对时已变化，请查询 game status", "uncertain")
    if route == "package/install":
        number = result.get("job", 0)
        require(type(number) is int and number > 0 and result.get("title") == args.title
                and result.get("accepted") is True and result.get("verified") is False,
                "安装受理回执异常，请先核对安装任务和游戏列表，勿重复提交", "uncertain")
        if not wait:
            return result
        until = time.monotonic() + wait
        while True:
            try:
                status = client.job_status(number, args.title)
            except Failure as exc:
                raise Failure("uncertain", "安装已受理，请先查询任务和游戏列表，勿重复提交",
                              {"job": number, "title": args.title}) from exc
            if status["verified"]:
                return status
            if (not status.get("active") and status.get("state") in ("failed", "error", "cancelled", "canceled")):
                raise Failure("failed", "安装任务未成功", {"job": number, "state": status["state"]})
            if time.monotonic() >= until:
                raise Failure("uncertain", "等待安装结果超时，请查询 game job 并核对标题，勿重复提交", {"job": number})
            time.sleep(min(2, max(0.1, until-time.monotonic())))
    return result


def main():
    args = parser().parse_args()
    try:
        result = run(args)
        code = 0
    except Failure as err:
        result = err.data
        code = {"input": 2, "unreachable": 3, "conflict": 4, "busy": 4, "stale": 4,
                "mismatch": 5, "uncertain": 7}.get(result.get("code"), 6)
    except (OSError, ValueError, TypeError, KeyError) as err:
        result = {"ok": False, "code": "local", "message": f"本地文件或数据格式异常（{type(err).__name__}）"}
        code = 8
    sys.stdout.buffer.write(canonical(result) + b"\n")
    return code


if __name__ == "__main__":
    raise SystemExit(main())
