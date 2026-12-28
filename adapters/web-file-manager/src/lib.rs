//! 仅访问用户指定的局域网 Web File Manager。不跟随重定向、不经代理、不自动重试。
use percent_encoding::{NON_ALPHANUMERIC, utf8_percent_encode};
use pslink_core::{
    Entry, Error, FileService, Fingerprint, Hasher, Health, Kind, MAX_TEXT, Result, Text,
};
use reqwest::{Client, RequestBuilder, Response, StatusCode, header};
use serde::Deserialize;
use serde_json::Value;
use std::{net::Ipv4Addr, time::Duration};
use tokio::{
    fs::File,
    io::{AsyncReadExt, AsyncWriteExt},
};
use tokio_util::io::ReaderStream;

const CONTROL_LIMIT: usize = 8 * 1024 * 1024;
const VERIFIED_VERSION: &str = "v1.18";

pub struct Wfm {
    endpoint: String,
    client: Client,
    timeout: Duration,
}

fn network(e: reqwest::Error) -> Error {
    let kind = if e.is_timeout() || e.is_connect() {
        Kind::Unreachable
    } else {
        Kind::Service
    };
    let msg = if e.is_timeout() {
        "文件服务响应超时"
    } else if e.is_connect() {
        "无法连接文件服务，请检查主机地址、端口和 Web File Manager 的运行状态"
    } else {
        "文件传输中断或响应异常"
    };
    Error::new(kind, format!("{msg} ({})", e.without_url()))
}

fn printable(s: &str) -> String {
    s.chars().filter(|c| !c.is_control()).take(200).collect()
}

async fn limited(mut r: Response, limit: usize) -> Result<Vec<u8>> {
    let mut b = Vec::new();
    while let Some(chunk) = r.chunk().await.map_err(network)? {
        if b.len() + chunk.len() > limit {
            return Err(Error::service("响应超过大小上限"));
        }
        b.extend_from_slice(&chunk);
    }
    Ok(b)
}

fn refused(status: StatusCode, v: &Value) -> Error {
    let msg = v["error"]
        .as_str()
        .or_else(|| v["error_code"].as_str())
        .unwrap_or("请求被拒绝");
    let kind = if status == StatusCode::CONFLICT || status == StatusCode::NOT_FOUND {
        Kind::Conflict
    } else {
        Kind::Service
    };
    Error::new(
        kind,
        format!(
            "Web File Manager HTTP {}：{}",
            status.as_u16(),
            printable(msg)
        ),
    )
}

async fn checked(req: RequestBuilder) -> Result<Response> {
    let reply = req.send().await.map_err(network)?;
    let status = reply.status();
    if status == StatusCode::OK {
        return Ok(reply);
    }
    let body = limited(reply, 65536).await?;
    let value = serde_json::from_slice(&body).unwrap_or(Value::Null);
    Err(refused(status, &value))
}

fn id(value: &Value) -> Result<u64> {
    value["task_id"]
        .as_u64()
        .filter(|x| *x != 0)
        .ok_or_else(|| Error::service("文件服务未返回有效任务 ID"))
}

fn encoded(s: &str) -> String {
    utf8_percent_encode(s, NON_ALPHANUMERIC).to_string()
}

// WFM v1.18 按单个字节把 UTF-8 文件名编码成 JSON 的 U+00xx 序列。
// 只在路径字段恢复字节，文件内容始终按原始字节传输。
fn decode_path(value: String) -> Result<String> {
    if value.is_ascii() || value.chars().any(|c| u32::from(c) > 255) {
        return Ok(value);
    }
    let bytes = value.chars().map(|c| c as u8).collect::<Vec<_>>();
    String::from_utf8(bytes).map_err(|_| Error::service("目录含非 UTF-8 名称，无法可靠识别路径"))
}

#[derive(Deserialize)]
struct Dir {
    path: String,
    entries: Vec<Entry>,
}

impl Wfm {
    pub fn new(host: Ipv4Addr, port: u16, seconds: u64) -> Result<Self> {
        if (!host.is_private() && !host.is_loopback()) || port == 0 || !(1..=600).contains(&seconds)
        {
            return Err(Error::input(
                "请使用局域网或回环 IPv4、有效端口和 1 到 600 秒的超时值",
            ));
        }
        let timeout = Duration::from_secs(seconds);
        let client = Client::builder()
            .no_proxy()
            .http1_only()
            .redirect(reqwest::redirect::Policy::none())
            .retry(reqwest::retry::never())
            .connect_timeout(timeout.min(Duration::from_secs(5)))
            .read_timeout(timeout)
            .user_agent(concat!("pslink/", env!("CARGO_PKG_VERSION")))
            .build()
            .map_err(network)?;
        Ok(Self {
            client,
            endpoint: format!("http://{host}:{port}"),
            timeout,
        })
    }

    fn get(&self, route: &str) -> RequestBuilder {
        self.client.get(format!("{}{route}", self.endpoint))
    }
    fn post(&self, route: &str) -> RequestBuilder {
        self.client.post(format!("{}{route}", self.endpoint))
    }

    async fn json(&self, req: RequestBuilder) -> Result<Value> {
        let r = checked(req).await?;
        let body = limited(r, CONTROL_LIMIT).await?;
        let v: Value =
            serde_json::from_slice(&body).map_err(|_| Error::service("服务返回了无效 JSON"))?;
        if v["ok"].as_bool() != Some(true) {
            return Err(refused(StatusCode::OK, &v));
        }
        Ok(v)
    }

    // 写入请求未收到明确答复时，不把超时视为「一定没写入」。
    async fn change(&self, req: RequestBuilder) -> Result<()> {
        self.json(req.timeout(self.timeout))
            .await
            .map(|_| ())
            .map_err(|e| match e.kind {
                Kind::Conflict => e,
                _ => Error::unknown(format!("服务未确认操作结果：{e}")),
            })
    }

    async fn send_body(
        &self,
        dir: &str,
        name: &str,
        task: u64,
        file: File,
        size: u64,
    ) -> Result<()> {
        let body =
            reqwest::Body::wrap_stream(ReaderStream::with_capacity(file.take(size), 256 * 1024));
        let req = self
            .post("/api/upload-file")
            .header(header::CONTENT_TYPE, "application/octet-stream")
            .header(header::CONTENT_LENGTH, size)
            .header("X-WFM-Task-ID", task)
            .header("X-WFM-Index", "1")
            .header("X-WFM-Path", encoded(dir))
            .header("X-WFM-Rel", encoded(name))
            .header("X-WFM-Size", size)
            .header("X-WFM-Overwrite", "0")
            .body(body);
        self.json(req).await.map(|_| ())
    }
}

impl FileService for Wfm {
    async fn health(&self) -> Result<Health> {
        let page = limited(
            checked(self.get("/").timeout(self.timeout)).await?,
            512 * 1024,
        )
        .await?;
        if !String::from_utf8_lossy(&page).contains("<title>PS5 Web File Manager</title>") {
            return Err(Error::service(
                "服务标识不符，请确认目标为 PS5 Web File Manager",
            ));
        }
        // 只读取公开界面版本，不执行脚本。
        let js = limited(
            checked(self.get("/main.js").timeout(self.timeout)).await?,
            2 * 1024 * 1024,
        )
        .await?;
        let text = String::from_utf8_lossy(&js);
        let version = text
            .lines()
            .find_map(|s| {
                s.trim()
                    .strip_prefix("const APP_VERSION = \"")?
                    .split_once('"')
                    .map(|x| x.0)
            })
            .filter(|s| {
                !s.is_empty()
                    && s.len() <= 32
                    && s.bytes()
                        .all(|c| c.is_ascii_alphanumeric() || b".-_".contains(&c))
            })
            .unwrap_or("unknown")
            .to_string();
        let reply = self
            .json(self.get("/api/tasks").timeout(self.timeout))
            .await?;
        let tasks = reply["tasks"]
            .as_array()
            .ok_or_else(|| Error::service("任务状态格式无法识别"))?;
        let busy = tasks
            .iter()
            .any(|t| !matches!(t["state"].as_str(), Some("done" | "failed" | "canceled")));
        Ok(Health {
            busy,
            write_supported: version == VERIFIED_VERSION,
            version,
        })
    }

    async fn list(&self, dir: &str) -> Result<Vec<Entry>> {
        let v = self
            .json(
                self.get("/api/list")
                    .query(&[("path", dir)])
                    .timeout(self.timeout),
            )
            .await?;
        if v["truncated"] == true {
            return Err(Error::service("目录列表不完整"));
        }
        let mut listing: Dir =
            serde_json::from_value(v).map_err(|e| Error::service(format!("无法解析目录：{e}")))?;
        if decode_path(listing.path)? != dir {
            return Err(Error::service("服务返回的目录与请求不匹配"));
        }
        for entry in &mut listing.entries {
            entry.name = decode_path(std::mem::take(&mut entry.name))?;
        }
        Ok(listing.entries)
    }

    async fn mkdir(&self, parent: &str, name: &str) -> Result<()> {
        self.change(
            self.post("/api/mkdir")
                .query(&[("path", parent), ("name", name)]),
        )
        .await
    }

    async fn download(
        &self,
        path: &str,
        size: u64,
        mut output: Option<&mut File>,
    ) -> Result<Fingerprint> {
        let task = self
            .json(
                self.post("/api/download/prepare")
                    .form(&[("paths", path)])
                    .timeout(self.timeout),
            )
            .await?;
        let mut req = self.get("/api/download").query(&[("id", id(&task)?)]);
        if let Some(v) = task["version"].as_str().filter(|s| !s.is_empty()) {
            req = req.query(&[("v", v), ("path", path)]);
        }
        let mut r = checked(req).await?;
        if r.content_length().is_some_and(|n| n != size) {
            return Err(Error::new(
                Kind::Mismatch,
                "下载长度与目录中记录的大小不一致",
            ));
        }
        let mut hash = Hasher::default();
        let mut left = size;
        while let Some(chunk) = r.chunk().await.map_err(network)? {
            left = left
                .checked_sub(chunk.len() as u64)
                .ok_or_else(|| Error::new(Kind::Mismatch, "下载超过预期长度"))?;
            hash.update(&chunk);
            if let Some(file) = output.as_deref_mut() {
                file.write_all(&chunk).await?;
            }
        }
        if left != 0 {
            return Err(Error::new(
                Kind::Mismatch,
                format!("文件未传完，还差 {left} 字节"),
            ));
        }
        Ok(hash.finish())
    }

    async fn upload_new(&self, parent: &str, name: &str, file: File, size: u64) -> Result<()> {
        let len = size.to_string();
        let task = self
            .json(
                self.post("/api/upload/prepare")
                    .form(&[
                        ("path", parent),
                        ("src", name),
                        ("total", len.as_str()),
                        ("count", "1"),
                        ("rels", name),
                        ("sizes", &len),
                    ])
                    .timeout(self.timeout),
            )
            .await?;
        if task["resume_pending"] == true {
            return Err(Error::conflict("服务报告未完成的同名上传，本次未继续"));
        }
        let task = id(&task)?;
        let sent = self.send_body(parent, name, task, file, size).await;
        let mut finish = self.post("/api/upload/finish").query(&[("task_id", task)]);
        if sent.is_err() {
            finish = finish.query(&[("interrupted", "1")]);
        }
        let result = self.change(finish).await;
        if let Err(e) = sent {
            return Err(Error::unknown(format!("未确认上传完成：{e}")));
        }
        result
    }

    async fn rename(&self, path: &str, name: &str) -> Result<()> {
        self.change(
            self.post("/api/rename")
                .query(&[("path", path), ("name", name)]),
        )
        .await
    }

    async fn read_text(&self, path: &str) -> Result<Text> {
        let r = checked(
            self.get("/api/text")
                .query(&[("path", path)])
                .timeout(self.timeout),
        )
        .await?;
        let version = r
            .headers()
            .get("X-Text-Version")
            .and_then(|v| v.to_str().ok())
            .filter(|v| v.len() == 16 && v.bytes().all(|b| b.is_ascii_hexdigit()))
            .ok_or_else(|| Error::service("未取得有效的文本版本标识，拒绝替换"))?
            .to_string();
        let bytes = limited(r, MAX_TEXT as usize).await?;
        Ok(Text { bytes, version })
    }

    async fn save_text(&self, path: &str, version: &str, data: Vec<u8>) -> Result<()> {
        self.change(
            self.post("/api/text/save")
                .query(&[("path", path), ("version", version)])
                .header(header::CONTENT_TYPE, "text/plain; charset=utf-8")
                .body(data),
        )
        .await
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn restrict_targets() {
        for ip in [
            Ipv4Addr::UNSPECIFIED,
            Ipv4Addr::BROADCAST,
            Ipv4Addr::new(203, 0, 113, 7),
        ] {
            assert!(Wfm::new(ip, 8888, 10).is_err());
        }
        assert!(Wfm::new(Ipv4Addr::LOCALHOST, 8888, 0).is_err());
    }
    #[test]
    fn byte_escaped_filenames() {
        let path = "/data/中文 + 日本語/é🎮.cfg";
        let escaped: String = path.bytes().map(char::from).collect();
        assert_eq!(decode_path(escaped).unwrap(), path);
        assert_eq!(decode_path(path.into()).unwrap(), path);
        assert!(decode_path(String::from("a\u{ff}")).is_err());
    }
    #[test]
    fn encodes_paths() {
        assert_eq!(encoded("a +/中"), "a%20%2B%2F%E4%B8%AD");
    }
}
