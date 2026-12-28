use crate::{
    Entry, Error, FileService, Fingerprint, Health, Kind, MAX_TEXT, Result, Root, local,
    paths::split,
};
use serde::Serialize;
use std::path::{Path, PathBuf};
use tokio::{fs::File, io::AsyncWriteExt};

#[derive(Default)]
pub struct PushOptions<'a> {
    pub mkdir: bool,
    pub restore: bool,
    pub dry_run: bool,
    pub expected_sha256: Option<&'a str>,
    pub backup: Option<&'a Path>,
}

#[derive(Debug, Serialize)]
pub struct Report {
    pub action: &'static str,
    pub remote: String,
    pub local: PathBuf,
    #[serde(flatten)]
    pub content: Fingerprint,
    pub verified: bool,
    pub manifest_checked: bool,
    pub dry_run: bool,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub backup: Option<PathBuf>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub previous_sha256: Option<String>,
    #[serde(skip_serializing_if = "Vec::is_empty")]
    pub create_dirs: Vec<String>,
}

impl Report {
    fn new(
        action: &'static str,
        remote: &str,
        local: &Path,
        content: Fingerprint,
        dry_run: bool,
    ) -> Self {
        Self {
            action,
            remote: remote.into(),
            local: local.into(),
            content,
            verified: false,
            manifest_checked: false,
            dry_run,
            backup: None,
            previous_sha256: None,
            create_dirs: vec![],
        }
    }
}

pub struct Workspace<S> {
    service: S,
    root: Root,
    health: Health,
}

impl<S: FileService> Workspace<S> {
    pub async fn connect(service: S, root: Root) -> Result<Self> {
        let health = service.health().await?;
        Ok(Self {
            service,
            root,
            health,
        })
    }

    pub fn health(&self) -> &Health {
        &self.health
    }

    fn ready(&self, write: bool) -> Result<()> {
        if self.health.busy {
            return Err(Error::conflict("文件服务有任务进行中，请等待该任务结束"));
        }
        if write && !self.health.write_supported {
            return Err(Error::service("未验证的 Web File Manager 版本，已禁用写入"));
        }
        Ok(())
    }

    // 每级使用服务返回的文件类型验证。拒绝穿过符号链接，拒绝大小写近似的同名目标。
    async fn lookup(&self, dir: &str, name: &str) -> Result<Option<Entry>> {
        let entries = self.service.list(dir).await?;
        let mut found = None;
        for e in entries {
            if e.name == name {
                if found.is_some() {
                    return Err(Error::service("服务返回重复条目"));
                }
                found = Some(e);
            } else if e.name.eq_ignore_ascii_case(name) {
                return Err(Error::conflict(format!(
                    "目录中有大小写不同的同名条目：{dir}/{name}"
                )));
            }
        }
        Ok(found)
    }

    async fn missing_dirs(&self, path: &str) -> Result<Vec<String>> {
        let mut current = "/data".to_string();
        let mut missing = Vec::new();
        for part in path.split('/').skip(2) {
            let next = format!("{current}/{part}");
            if missing.is_empty() {
                match self.lookup(&current, part).await? {
                    Some(e) if e.kind == "d" => (),
                    Some(_) => {
                        return Err(Error::conflict(format!(
                            "目录路径含非目录或符号链接：{next}"
                        )));
                    }
                    None => missing.push(next.clone()),
                }
            } else {
                missing.push(next.clone());
            }
            current = next;
        }
        Ok(missing)
    }

    async fn check_dir(&self, dir: &str) -> Result<()> {
        if let Some(first) = self.missing_dirs(dir).await?.first() {
            return Err(Error::conflict(format!("远程目录不存在：{first}")));
        }
        Ok(())
    }

    async fn stat(&self, path: &str) -> Result<Option<Entry>> {
        let (dir, name) = split(path);
        self.check_dir(dir).await?;
        let entry = self.lookup(dir, name).await?;
        if entry.as_ref().is_some_and(|e| e.kind != "-") {
            return Err(Error::conflict(format!("拒绝操作非普通文件：{path}")));
        }
        Ok(entry)
    }

    async fn file(&self, path: &str) -> Result<Entry> {
        self.stat(path)
            .await?
            .ok_or_else(|| Error::conflict(format!("远程文件不存在：{path}")))
    }

    pub async fn doctor(&self) -> Result<Vec<String>> {
        let missing = self.missing_dirs(self.root.path()).await?;
        if missing.is_empty() {
            self.service.list(self.root.path()).await?;
        }
        Ok(missing)
    }

    pub async fn list(&self, relative: &str) -> Result<Vec<Entry>> {
        let dir = self.root.join(relative, true)?;
        self.check_dir(&dir).await?;
        let mut entries = self.service.list(&dir).await?;
        entries.sort_by(|a, b| a.name.cmp(&b.name));
        Ok(entries)
    }

    async fn read_remote(&self, path: &str, out: Option<&mut File>) -> Result<Fingerprint> {
        let before = self.file(path).await?;
        let got = self.service.download(path, before.size, out).await?;
        if got.bytes != before.size {
            return Err(Error::new(Kind::Mismatch, "远程文件长度与目录记录不一致"));
        }
        if self.file(path).await? != before {
            return Err(Error::conflict("读取期间远程文件已变化"));
        }
        Ok(got)
    }

    pub async fn verify(&self, local_path: &Path, relative: &str) -> Result<Report> {
        self.ready(false)?;
        let path = self.root.join(relative, false)?;
        let mut source = local::input(local_path).await?;
        let hash = local::hash(&mut source).await?;
        hash.compare(&self.read_remote(&path, None).await?)?;
        let mut report = Report::new("verify", &path, local_path, hash, false);
        report.verified = true;
        Ok(report)
    }

    async fn backup(
        &self,
        relative: &str,
        dest: &Path,
        expected: Option<&Fingerprint>,
    ) -> Result<Fingerprint> {
        let path = self.root.join(relative, false)?;
        let stage = local::stage(dest)?;
        let mut out = File::from_std(stage.reopen()?);
        let fp = self.read_remote(&path, Some(&mut out)).await?;
        out.flush().await?;
        out.sync_all().await?;
        drop(out);
        if let Some(expected) = expected {
            expected.compare(&fp)?;
        }
        let second = self.read_remote(&path, None).await?;
        fp.compare(&second)
            .map_err(|e| e.context("远程两次读取不一致，已放弃备份"))?;
        let mut reread = File::from_std(stage.reopen()?);
        fp.compare(&local::hash(&mut reread).await?)?;
        drop(reread);
        local::publish(stage, dest, relative, &fp)?;
        Ok(fp)
    }

    pub async fn pull(&self, relative: &str, dest: &Path) -> Result<Report> {
        self.ready(false)?;
        let path = self.root.join(relative, false)?;
        let fp = self.backup(relative, dest, None).await?;
        let mut report = Report::new("pull", &path, dest, fp, false);
        report.verified = true;
        Ok(report)
    }

    pub async fn push(&self, src: &Path, relative: &str, opts: PushOptions<'_>) -> Result<Report> {
        let path = self.root.writable(relative)?;
        self.ready(!opts.dry_run)?;
        let mut file = local::input(src).await?;
        match (opts.expected_sha256, opts.backup) {
            (Some(expected), Some(backup)) if !opts.mkdir => {
                return self
                    .replace(src, relative, expected, backup, &opts, file)
                    .await;
            }
            (None, None) => (),
            _ => {
                return Err(Error::input(
                    "替换须同时指定 --replace-text 和 --backup，不能与 --mkdir 一起使用",
                ));
            }
        }
        let (parent, name) = split(&path);
        let dirs = self.missing_dirs(parent).await?;
        if dirs
            .first()
            .is_some_and(|first| !first.starts_with(self.root.path()))
        {
            return Err(Error::conflict(
                "工作目录的上级目录不存在，禁止在工作区之外创建目录",
            ));
        }
        if !dirs.is_empty() && !opts.mkdir {
            return Err(Error::conflict(format!(
                "目录不存在：{}。确认后加 --mkdir 以创建目录",
                dirs[0]
            )));
        }
        if dirs.is_empty() && self.lookup(parent, name).await?.is_some() {
            return Err(Error::conflict(
                "目标已存在，未覆盖。可改名、执行 verify 或显式替换文本配置",
            ));
        }
        let mut report = Report::new(
            "create",
            &path,
            src,
            local::hash(&mut file).await?,
            opts.dry_run,
        );
        if opts.restore {
            local::check_manifest(src, relative, &report.content).await?;
            report.manifest_checked = true;
        }
        report.create_dirs = dirs;
        if opts.dry_run {
            return Ok(report);
        }
        for dir in &report.create_dirs {
            let (base, leaf) = split(dir);
            self.check_dir(base).await?;
            if self.lookup(base, leaf).await?.is_some() {
                return Err(Error::conflict("创建目录前远程内容已变化"));
            }
            self.service
                .mkdir(base, leaf)
                .await
                .map_err(|e| e.context(format!("创建 {dir} 失败，请核对已创建的目录")))?;
        }
        self.check_dir(parent).await?;
        let stage = format!("pslink-{}.part", uuid::Uuid::new_v4().simple());
        let staged = format!("{parent}/{stage}");
        if staged.len() > 1000 {
            return Err(Error::input("目标目录过长，无法暂存"));
        }
        if self.lookup(parent, name).await?.is_some()
            || self.lookup(parent, &stage).await?.is_some()
        {
            return Err(Error::conflict("上传前目录发生变化，已中止"));
        }

        // 暂存名由本次操作独占。中断时不盲目重传、不删除归属不确定的文件。
        self.service
            .upload_new(parent, &stage, file, report.content.bytes)
            .await
            .map_err(|e| e.context(format!("暂存上传未确认，请核对 {staged}")))?;
        let pending = async {
            report
                .content
                .compare(&self.read_remote(&staged, None).await?)?;
            let mut again = local::input(src).await?;
            report
                .content
                .compare(&local::hash(&mut again).await?)
                .map_err(|e| e.context("上传期间本地文件发生变化"))?;
            if self.stat(&path).await?.is_some() {
                return Err(Error::conflict("目标在上传过程中出现，已停止"));
            }
            Ok::<_, Error>(())
        }
        .await;
        pending.map_err(|e| e.context(format!("文件未发布，暂存路径 {staged}")))?;
        // 服务不提供原子 no-replace；最后一步仍要求对同一目标独占写入。
        let published = self.service.rename(&staged, name).await;
        self.confirm(&report, published, Some(&staged)).await?;
        report.verified = true;
        Ok(report)
    }

    async fn replace(
        &self,
        src: &Path,
        relative: &str,
        expected: &str,
        backup: &Path,
        opts: &PushOptions<'_>,
        file: File,
    ) -> Result<Report> {
        let dry_run = opts.dry_run;
        if expected.len() != 64 || !expected.bytes().all(|b| b.is_ascii_hexdigit()) {
            return Err(Error::input("--replace-text 需要原文件的 64 位 SHA-256"));
        }
        let path = self.root.writable(relative)?;
        if !matches!(
            path.rsplit('.')
                .next()
                .unwrap_or("")
                .to_ascii_lowercase()
                .as_str(),
            "ini" | "cfg" | "txt" | "json" | "yaml" | "yml" | "conf" | "xml"
        ) {
            return Err(Error::input("仅支持替换文本配置文件"));
        }
        let new = local::small_text(file).await?;
        let new_fingerprint = Fingerprint::of(&new);
        if opts.restore {
            local::check_manifest(src, relative, &new_fingerprint).await?;
        }
        local::check_new(backup)?;
        if self.file(&path).await?.size > MAX_TEXT {
            return Err(Error::input("远程配置超过 1 MiB"));
        }
        let old = self.service.read_text(&path).await?;
        let prior = Fingerprint::of(&old.bytes);
        if !prior.sha256.eq_ignore_ascii_case(expected) {
            return Err(Error::conflict(format!(
                "原文件已变化，当前 SHA-256 {}，未写入",
                prior.sha256
            )));
        }
        local::compatible(&old.bytes, &new)?;
        let mut report = Report::new("replace_text", &path, src, new_fingerprint, dry_run);
        report.manifest_checked = opts.restore;
        report.previous_sha256 = Some(prior.sha256.clone());
        if prior == report.content {
            report.action = "unchanged";
            report.verified = true;
            return Ok(report);
        }
        report.backup = Some(backup.to_owned());
        if dry_run {
            return Ok(report);
        }
        self.backup(relative, backup, Some(&prior)).await?;
        let write = async {
            let fresh = self.file(&path).await?;
            if fresh.size != prior.bytes {
                return Err(Error::conflict("备份后目标大小变化，已停止"));
            }
            let current = self.service.read_text(&path).await?;
            if old.bytes != current.bytes || old.version != current.version {
                return Err(Error::conflict("备份后目标发生变化，已停止"));
            }
            if local::small_text(local::input(src).await?).await? != new {
                return Err(Error::conflict("备份后本地文件发生变化，已停止"));
            }
            let saved = self.service.save_text(&path, &old.version, new).await;
            self.confirm(&report, saved, None).await
        }
        .await;
        write.map_err(|e| e.context(format!("原文件已备份至 {}", backup.display())))?;
        report.verified = true;
        Ok(report)
    }

    async fn confirm(
        &self,
        report: &Report,
        result: Result<()>,
        staged: Option<&str>,
    ) -> Result<()> {
        if let Err(ref e) = result
            && e.kind != Kind::Unknown
        {
            return result;
        }
        let detail = match &result {
            Err(e) => format!("提交返回异常：{e}"),
            Ok(_) => "提交请求已被接受".into(),
        };
        let remote = self.read_remote(&report.remote, None).await.map_err(|e| {
            Error::unknown(format!(
                "{detail}，无法核实目标文件。请先运行 verify，勿直接重试。{e}"
            ))
        })?;
        if let Some(path) = staged
            && result.is_err()
            && self
                .stat(path)
                .await
                .map_err(|e| Error::unknown(format!("{detail}，暂存文件状态未知：{e}")))?
                .is_some()
        {
            return Err(Error::unknown(format!("{detail}，暂存文件仍存在：{path}")));
        }
        report
            .content
            .compare(&remote)
            .map_err(|e| e.context(detail))
    }
}
