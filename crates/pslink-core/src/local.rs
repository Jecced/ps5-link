use crate::{Error, Fingerprint, Hasher, Kind, MAX_TEXT, Result};
use serde::{Deserialize, Serialize};
use std::io::{ErrorKind, Write};
use std::path::{Path, PathBuf};
use tempfile::NamedTempFile;
use tokio::{
    fs::File,
    io::{AsyncReadExt, AsyncSeekExt},
};

pub async fn input(path: &Path) -> Result<File> {
    if !tokio::fs::symlink_metadata(path)
        .await
        .map_err(|e| Error::from(e).context(path.display()))?
        .is_file()
    {
        return Err(Error::input("本地输入须为普通文件，不能是目录或符号链接"));
    }
    let file = File::open(path).await?;
    if !file.metadata().await?.is_file() {
        return Err(Error::input("文件类型已变化"));
    }
    Ok(file)
}

pub async fn hash(file: &mut File) -> Result<Fingerprint> {
    let mut buf = vec![0_u8; 256 * 1024];
    let mut h = Hasher::default();
    loop {
        let n = file.read(&mut buf).await?;
        if n == 0 {
            break;
        }
        h.update(&buf[..n]);
    }
    file.rewind().await?;
    Ok(h.finish())
}

pub async fn small_text(file: File) -> Result<Vec<u8>> {
    let mut bytes = Vec::new();
    file.take(MAX_TEXT + 1).read_to_end(&mut bytes).await?;
    check_utf8(&bytes)?;
    Ok(bytes)
}

fn check_utf8(bytes: &[u8]) -> Result<()> {
    if bytes.len() as u64 > MAX_TEXT || bytes.contains(&0) || std::str::from_utf8(bytes).is_err() {
        return Err(Error::input(
            "条件替换只支持不超过 1 MiB、无 NUL 的 UTF-8 文件",
        ));
    }
    Ok(())
}

// WFM 编辑器保存时会沿用原文件的 BOM 和换行风格。提前拒绝无法逐字节还原的内容。
fn eol(data: &[u8]) -> Result<Option<&'static str>> {
    let mut style = None;
    let mut i = 0;
    while i < data.len() {
        let kind = match data[i] {
            b'\r' if data.get(i + 1) == Some(&b'\n') => {
                i += 1;
                "CRLF"
            }
            b'\r' => "CR",
            b'\n' => "LF",
            _ => {
                i += 1;
                continue;
            }
        };
        if style.is_some_and(|s| s != kind) {
            return Err(Error::input("配置含混合换行符，无法保证原样保存"));
        }
        style = Some(kind);
        i += 1;
    }
    Ok(style)
}

pub fn compatible(old: &[u8], new: &[u8]) -> Result<()> {
    check_utf8(old)?;
    check_utf8(new)?;
    let bom = b"\xef\xbb\xbf";
    if old.starts_with(bom) != new.starts_with(bom)
        || eol(old)?.unwrap_or("LF") != eol(new)?.unwrap_or("LF")
    {
        return Err(Error::input(
            "新旧配置的 BOM 或换行风格不同，请先在本地统一格式",
        ));
    }
    Ok(())
}

pub fn manifest_path(path: &Path) -> PathBuf {
    let mut name = path.as_os_str().to_os_string();
    name.push(".pslink.json");
    PathBuf::from(name)
}

fn parent(p: &Path) -> &Path {
    p.parent()
        .filter(|x| !x.as_os_str().is_empty())
        .unwrap_or(Path::new("."))
}

pub fn check_new(path: &Path) -> Result<()> {
    if path.file_name().is_none() || !parent(path).is_dir() {
        return Err(Error::input(format!(
            "本地目标须为文件，且父目录必须存在：{}",
            path.display()
        )));
    }
    for p in [path, &manifest_path(path)] {
        match std::fs::symlink_metadata(p) {
            Ok(_) => {
                return Err(Error::conflict(format!(
                    "本地文件已存在，未覆盖：{}",
                    p.display()
                )));
            }
            Err(e) if e.kind() == ErrorKind::NotFound => (),
            Err(e) => return Err(e.into()),
        }
    }
    Ok(())
}

#[derive(Serialize, Deserialize)]
struct Manifest {
    format: u8,
    relative_path: String,
    #[serde(flatten)]
    fingerprint: Fingerprint,
    captured_unix_seconds: u64,
}

// 清单只用来核对用户提供的目标，绝不从清单构造写入路径。
pub async fn check_manifest(path: &Path, relative: &str, content: &Fingerprint) -> Result<()> {
    let sidecar = manifest_path(path);
    let mut raw = Vec::new();
    input(&sidecar)
        .await?
        .take(16 * 1024 + 1)
        .read_to_end(&mut raw)
        .await?;
    if raw.len() > 16 * 1024 {
        return Err(Error::input("备份清单超过 16 KiB"));
    }
    let record: Manifest = serde_json::from_slice(&raw)
        .map_err(|_| Error::input(format!("无法解析备份清单 {}", sidecar.display())))?;
    if record.format != 1 {
        return Err(Error::input("不支持此备份清单格式"));
    }
    if record.relative_path != relative {
        return Err(Error::conflict("还原目标与清单中的相对路径不同，未写入"));
    }
    record
        .fingerprint
        .compare(content)
        .map_err(|e| e.context("本地备份与清单不一致，未写入"))
}

pub fn stage(path: &Path) -> Result<NamedTempFile> {
    check_new(path)?;
    Ok(NamedTempFile::new_in(parent(path))?)
}

// 临时文件与结果同目录。即使检查后目标被其他程序创建，也不覆盖它。
pub fn publish(tmp: NamedTempFile, dest: &Path, rel: &str, fp: &Fingerprint) -> Result<()> {
    let manifest = Manifest {
        format: 1,
        relative_path: rel.to_owned(),
        fingerprint: fp.clone(),
        captured_unix_seconds: std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .unwrap_or_default()
            .as_secs(),
    };
    let mut info = NamedTempFile::new_in(parent(dest))?;
    serde_json::to_writer_pretty(&mut info, &manifest)
        .map_err(|e| Error::new(Kind::Local, e.to_string()))?;
    info.write_all(b"\n")?;
    info.as_file().sync_all()?;
    check_new(dest)?;
    tmp.persist_noclobber(dest)
        .map_err(|e| Error::from(e.error))?;
    info.persist_noclobber(manifest_path(dest)).map_err(|e| {
        Error::from(e.error).context(format!("文件已保存到 {}，写清单失败", dest.display()))
    })?;
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn preserve_format() {
        assert!(compatible(b"a\n", b"b\n").is_ok());
        assert!(compatible(b"abc\r\n", b"x\n").is_err());
        assert!(compatible(b"abc", b"x\ry").is_err());
        assert!(compatible(b"x\r\ny\r", b"b").is_err());
        assert!(compatible(b"\xef\xbb\xbfabc", b"abc").is_err());
        assert!(compatible(&[0xff], b"xyz").is_err());
        assert!(compatible(b"", b"a\0").is_err());
        assert!(compatible(b"a", &vec![b'a'; MAX_TEXT as usize + 1]).is_err());
    }
    #[test]
    fn local_conflict() {
        let dir = tempfile::tempdir().unwrap();
        let dst = dir.path().join("file");
        let mut part = stage(&dst).unwrap();
        part.write_all(b"a").unwrap();
        std::fs::write(&dst, "changed").unwrap();
        assert_eq!(
            publish(part, &dst, "file", &Fingerprint::of(b"a"))
                .unwrap_err()
                .kind,
            Kind::Conflict
        );
        assert_eq!(std::fs::read(&dst).unwrap(), b"changed");
    }
}
