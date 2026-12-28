use crate::{Error, Result};

/// 所有远程路径均已验证并相对于 /data 解析；禁止把服务返回的路径当作下一次请求的输入。
#[derive(Clone, Debug)]
pub struct Root(String);

fn component(s: &str) -> Result<()> {
    if s.is_empty()
        || s == "."
        || s == ".."
        || s.trim() != s
        || s.len() > 255
        || s.contains(['\\', '/', ':', '%'])
        || s.chars().any(char::is_control)
    {
        return Err(Error::input(format!("远程路径段无效：{s:?}")));
    }
    Ok(())
}

fn checked(path: String) -> Result<String> {
    if path.len() > 1000 {
        return Err(Error::input("远程路径超过 1000 字节"));
    }
    Ok(path)
}

impl Root {
    pub fn new(value: &str) -> Result<Self> {
        let value = value.strip_suffix('/').unwrap_or(value);
        if value != "/data" && !value.starts_with("/data/") {
            return Err(Error::input("根目录须为 /data 或其子目录"));
        }
        for item in value[1..].split('/') {
            component(item)?;
        }
        Ok(Self(checked(value.to_owned())?))
    }
    pub fn path(&self) -> &str {
        &self.0
    }

    pub fn join(&self, relative: &str, directory: bool) -> Result<String> {
        if directory && relative == "." {
            return Ok(self.0.clone());
        }
        for item in relative.split('/') {
            component(item)?;
        }
        checked(format!("{}/{relative}", self.0))
    }

    pub fn writable(&self, relative: &str) -> Result<String> {
        let full = self.join(relative, false)?;
        if self.0 == "/data" || self.0.eq_ignore_ascii_case("/data/homebrew") {
            return Err(Error::input("写入时请通过 --root 指定单独的项目目录"));
        }
        if full.split('/').any(|s| {
            matches!(
                s.to_ascii_lowercase().as_str(),
                "save" | "saves" | "savedata" | "save_data" | "savedatabackup"
            )
        }) || full.to_ascii_lowercase().ends_with(".sav")
        {
            return Err(Error::input("v0.1.0 禁止写入存档目录和 .sav 文件"));
        }
        Ok(full)
    }
}

pub(crate) fn split(full: &str) -> (&str, &str) {
    full.rsplit_once('/').expect("已验证的绝对远程路径")
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn stays_in_project() {
        for p in [
            "/",
            "/data/..",
            "/data-x/p",
            "/mnt",
            "/data//a",
            "data/app",
            "/data/%2e%2e",
        ] {
            assert!(Root::new(p).is_err(), "{p}");
        }
        let root = Root::new("/data/实验/").unwrap();
        assert_eq!(root.join(".", true).unwrap(), "/data/实验");
        assert_eq!(
            root.writable("demo/a + b.ini").unwrap(),
            "/data/实验/demo/a + b.ini"
        );
        for p in [
            "",
            ".",
            "..",
            "a/../b",
            "/tmp/file",
            "a//b",
            "a\\b",
            "a:stream",
            "a\nb",
            " %2e%2e",
            "%2F",
            "a/",
            "user/Save/option",
            "slot.sav",
            "A.SAV",
        ] {
            assert!(root.writable(p).is_err(), "{p:?}");
        }
        assert!(Root::new("/data").unwrap().writable("test.txt").is_err());
        assert!(
            Root::new("/data/homebrew")
                .unwrap()
                .writable("test.txt")
                .is_err()
        );
        assert!(Root::new("/data/saves").unwrap().writable("slot").is_err());
    }
}
