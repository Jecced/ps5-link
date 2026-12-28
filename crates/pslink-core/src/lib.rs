//! PS5 Link：文件传输和一致性检查，与 HTTP 和命令行解耦。
mod error;
mod local;
mod paths;
mod transfer;
pub use error::{Error, Kind, Result};
pub use paths::Root;
pub use transfer::{PushOptions, Report, Workspace};

use serde::{Deserialize, Serialize};
use sha2::{Digest, Sha256};
use tokio::fs::File;

#[derive(Debug, Clone, Serialize, Deserialize, PartialEq, Eq)]
pub struct Entry {
    pub name: String,
    #[serde(rename = "type")]
    pub kind: String,
    pub size: u64,
    pub mtime: i64,
}

#[derive(Debug, Clone, Serialize)]
pub struct Health {
    pub version: String,
    pub busy: bool,
    pub write_supported: bool,
}

#[derive(Debug, Clone, Serialize, Deserialize, PartialEq, Eq)]
pub struct Fingerprint {
    pub bytes: u64,
    pub sha256: String,
}

#[derive(Default)]
pub struct Hasher {
    sum: Sha256,
    size: u64,
}

impl Hasher {
    pub fn update(&mut self, data: &[u8]) {
        self.sum.update(data);
        self.size += data.len() as u64;
    }
    pub fn finish(self) -> Fingerprint {
        Fingerprint {
            bytes: self.size,
            sha256: format!("{:x}", self.sum.finalize()),
        }
    }
}

impl Fingerprint {
    pub fn of(data: &[u8]) -> Self {
        let mut h = Hasher::default();
        h.update(data);
        h.finish()
    }
    pub fn compare(&self, other: &Self) -> Result<()> {
        if self == other {
            return Ok(());
        }
        Err(Error::new(
            Kind::Mismatch,
            format!(
                "校验不一致。预期 {} 字节 SHA-256 {}，实际 {} 字节 SHA-256 {}",
                self.bytes, self.sha256, other.bytes, other.sha256
            ),
        ))
    }
}

pub const MAX_TEXT: u64 = 1024 * 1024;

pub struct Text {
    pub bytes: Vec<u8>,
    pub version: String,
}

/// 由客户端实现服务适配。所有方法通过泛型静态派发，操作按顺序进行。
#[allow(async_fn_in_trait)]
pub trait FileService {
    async fn health(&self) -> Result<Health>;
    async fn list(&self, dir: &str) -> Result<Vec<Entry>>;
    async fn mkdir(&self, parent: &str, name: &str) -> Result<()>;
    async fn download(
        &self,
        path: &str,
        size: u64,
        output: Option<&mut File>,
    ) -> Result<Fingerprint>;
    async fn upload_new(&self, parent: &str, name: &str, file: File, size: u64) -> Result<()>;
    async fn rename(&self, path: &str, name: &str) -> Result<()>;
    async fn read_text(&self, path: &str) -> Result<Text>;
    async fn save_text(&self, path: &str, version: &str, data: Vec<u8>) -> Result<()>;
}
