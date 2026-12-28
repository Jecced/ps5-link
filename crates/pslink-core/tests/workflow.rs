//! 在本地模拟冲突和中断，测试不接触真实设备。
use pslink_core::{
    Entry, Error, FileService, Fingerprint, Health, Kind, PushOptions, Result, Root, Text,
    Workspace,
};
use std::cell::{Cell, RefCell};
use std::collections::BTreeMap;
use std::rc::Rc;
use tokio::fs::File;
use tokio::io::{AsyncReadExt, AsyncWriteExt};

const PROJECT: &str = "/data/lab";
const TARGET: &str = "/data/lab/options.ini";
const OLD: &[u8] = b"v=1\n";
const NEW: &[u8] = b"v=2\n";

#[derive(Clone, Copy, PartialEq, Eq, Default)]
enum Fault {
    #[default]
    None,
    Interrupted,
    ChangeSecondRead,
    MutateAfterBackup,
    CorruptStage,
    LateFile,
    LostRenameReply,
    LostSaveReply,
    NoReadback,
    Symlink,
    Busy,
    ReadOnly,
}

#[derive(Default, Clone)]
struct Service {
    fault: Fault,
    files: Rc<RefCell<BTreeMap<String, Vec<u8>>>>,
    reads: Rc<Cell<usize>>,
    writes: Rc<Cell<usize>>,
}

impl Service {
    async fn setup(fault: Fault, has_target: bool) -> (Self, Workspace<Self>) {
        let s = Self {
            fault,
            ..Self::default()
        };
        if has_target {
            s.files.borrow_mut().insert(TARGET.into(), OLD.to_vec());
        }
        let workspace = Workspace::connect(s.clone(), Root::new(PROJECT).unwrap())
            .await
            .unwrap();
        (s, workspace)
    }
    fn content(&self, path: &str) -> Vec<u8> {
        self.files.borrow().get(path).unwrap().clone()
    }
    fn write(&self, path: &str, data: Vec<u8>) {
        self.writes.set(self.writes.get() + 1);
        self.files.borrow_mut().insert(path.into(), data);
    }
}

impl FileService for Service {
    async fn health(&self) -> Result<Health> {
        Ok(Health {
            version: "test".into(),
            busy: self.fault == Fault::Busy,
            write_supported: self.fault != Fault::ReadOnly,
        })
    }
    async fn list(&self, dir: &str) -> Result<Vec<Entry>> {
        if dir == "/data" {
            return Ok(vec![Entry {
                name: "lab".into(),
                kind: if self.fault == Fault::Symlink {
                    "l"
                } else {
                    "d"
                }
                .into(),
                size: 0,
                mtime: 0,
            }]);
        }
        assert_eq!(dir, PROJECT);
        Ok(self
            .files
            .borrow()
            .iter()
            .map(|(path, data)| Entry {
                name: path.rsplit('/').next().unwrap().into(),
                kind: "-".into(),
                size: data.len() as u64,
                mtime: 1,
            })
            .collect())
    }
    async fn mkdir(&self, _: &str, _: &str) -> Result<()> {
        panic!("此测试不允许建目录")
    }
    async fn download(
        &self,
        path: &str,
        _: u64,
        mut out: Option<&mut File>,
    ) -> Result<Fingerprint> {
        let count = self.reads.get() + 1;
        self.reads.set(count);
        let mut data = self.content(path);
        if self.fault == Fault::Interrupted {
            if let Some(f) = out.as_mut() {
                f.write_all(&data[..1]).await?;
            }
            return Err(Error::new(Kind::Unreachable, "模拟下载中断"));
        }
        if self.fault == Fault::NoReadback && path == TARGET {
            return Err(Error::service("模拟提交后连接丢失"));
        }
        if self.fault == Fault::ChangeSecondRead && count == 2 {
            data[0] ^= 1;
        }
        if let Some(f) = out {
            f.write_all(&data).await?;
        }
        Ok(Fingerprint::of(&data))
    }
    async fn upload_new(&self, parent: &str, name: &str, mut file: File, size: u64) -> Result<()> {
        assert_eq!(parent, PROJECT);
        assert!(name.starts_with("pslink-") && name.ends_with(".part"));
        let mut data = Vec::new();
        file.read_to_end(&mut data).await?;
        assert_eq!(size, data.len() as u64);
        if self.fault == Fault::CorruptStage {
            data[0] ^= 1;
        }
        self.write(&format!("{parent}/{name}"), data);
        if self.fault == Fault::LateFile {
            self.files.borrow_mut().insert(TARGET.into(), OLD.to_vec());
        }
        Ok(())
    }
    async fn rename(&self, path: &str, name: &str) -> Result<()> {
        assert_eq!(name, "options.ini");
        assert!(!self.files.borrow().contains_key(TARGET));
        let data = self.files.borrow_mut().remove(path).unwrap();
        self.write(TARGET, data);
        if self.fault == Fault::LostRenameReply {
            return Err(Error::unknown("改名应答丢失"));
        }
        Ok(())
    }
    async fn read_text(&self, path: &str) -> Result<Text> {
        if self.fault == Fault::MutateAfterBackup && self.reads.get() >= 2 {
            self.files
                .borrow_mut()
                .insert(TARGET.into(), b"v=3\n".to_vec());
        }
        let bytes = self.content(path);
        Ok(Text {
            version: Fingerprint::of(&bytes).sha256,
            bytes,
        })
    }
    async fn save_text(&self, path: &str, version: &str, data: Vec<u8>) -> Result<()> {
        assert_eq!(version, Fingerprint::of(&self.content(path)).sha256);
        self.write(path, data);
        if self.fault == Fault::LostSaveReply {
            return Err(Error::unknown("保存应答丢失"));
        }
        Ok(())
    }
}

#[tokio::test]
async fn incomplete_backups_are_never_published() {
    for (fault, kind) in [
        (Fault::Interrupted, Kind::Unreachable),
        (Fault::ChangeSecondRead, Kind::Mismatch),
    ] {
        let dir = tempfile::tempdir().unwrap();
        let (s, w) = Service::setup(fault, true).await;
        let err = w
            .pull("options.ini", &dir.path().join("backup.ini"))
            .await
            .unwrap_err();
        assert_eq!(err.kind, kind);
        assert_eq!(std::fs::read_dir(dir.path()).unwrap().count(), 0);
        assert_eq!(s.content(TARGET), OLD);
    }
}

#[tokio::test]
async fn only_verified_files_are_published() {
    let dir = tempfile::tempdir().unwrap();
    let file = dir.path().join("new.ini");
    std::fs::write(&file, NEW).unwrap();
    for (fault, kind) in [
        (Fault::CorruptStage, Kind::Mismatch),
        (Fault::LateFile, Kind::Conflict),
    ] {
        let (s, w) = Service::setup(fault, false).await;
        let err = w
            .push(&file, "options.ini", PushOptions::default())
            .await
            .unwrap_err();
        assert_eq!(err.kind, kind);
        assert_eq!(s.writes.get(), 1);
        if fault == Fault::LateFile {
            assert_eq!(s.content(TARGET), OLD);
        } else {
            assert!(!s.files.borrow().contains_key(TARGET));
        }
    }
}

#[tokio::test]
async fn lost_rename_ack_is_checked_without_repeating_the_write() {
    let dir = tempfile::tempdir().unwrap();
    let file = dir.path().join("new.ini");
    std::fs::write(&file, NEW).unwrap();
    for fault in [Fault::LostRenameReply, Fault::NoReadback] {
        let (s, w) = Service::setup(fault, false).await;
        let result = w.push(&file, "options.ini", PushOptions::default()).await;
        if fault == Fault::NoReadback {
            assert_eq!(result.unwrap_err().kind, Kind::Unknown);
        } else {
            assert!(result.unwrap().verified);
        }
        assert_eq!(s.content(TARGET), NEW);
        assert_eq!(s.writes.get(), 2);
    }
}

#[tokio::test]
async fn replacement_keeps_a_verified_backup_and_honors_concurrent_edits() {
    for fault in [
        Fault::LostSaveReply,
        Fault::MutateAfterBackup,
        Fault::Interrupted,
        Fault::ChangeSecondRead,
    ] {
        let dir = tempfile::tempdir().unwrap();
        let file = dir.path().join("new.ini");
        let backup = dir.path().join("old.ini");
        std::fs::write(&file, NEW).unwrap();
        let (s, w) = Service::setup(fault, true).await;
        let expected = Fingerprint::of(OLD).sha256;
        let result = w
            .push(
                &file,
                "options.ini",
                PushOptions {
                    expected_sha256: Some(&expected),
                    backup: Some(&backup),
                    ..Default::default()
                },
            )
            .await;
        if matches!(fault, Fault::Interrupted | Fault::ChangeSecondRead) {
            assert!(result.is_err());
            assert_eq!(s.writes.get(), 0);
            assert!(!backup.exists());
            assert_eq!(s.content(TARGET), OLD);
            continue;
        }
        assert_eq!(std::fs::read(backup).unwrap(), OLD);
        let meta: serde_json::Value =
            serde_json::from_slice(&std::fs::read(dir.path().join("old.ini.pslink.json")).unwrap())
                .unwrap();
        assert_eq!(meta["sha256"], expected);
        assert_eq!(meta["relative_path"], "options.ini");
        if fault == Fault::LostSaveReply {
            assert!(result.unwrap().verified);
            assert_eq!(s.writes.get(), 1);
            assert_eq!(s.content(TARGET), NEW);
        } else {
            assert_eq!(result.unwrap_err().kind, Kind::Conflict);
            assert_eq!(s.writes.get(), 0);
            assert_eq!(s.content(TARGET), b"v=3\n");
        }
    }
}

#[tokio::test]
async fn restore_matches_path_and_content_before_writing() {
    let dir = tempfile::tempdir().unwrap();
    let file = dir.path().join("local.ini");
    let (s, w) = Service::setup(Fault::None, true).await;
    w.pull("options.ini", &file).await.unwrap();
    s.files.borrow_mut().clear();
    let restore = || PushOptions {
        restore: true,
        ..Default::default()
    };
    let wrong = w.push(&file, "different.ini", restore()).await.unwrap_err();
    assert_eq!(wrong.kind, Kind::Conflict);
    std::fs::write(&file, NEW).unwrap();
    let bad = w.push(&file, "options.ini", restore()).await.unwrap_err();
    assert_eq!(bad.kind, Kind::Mismatch);
    assert_eq!(s.writes.get(), 0);
    std::fs::write(&file, OLD).unwrap();
    let preview = w
        .push(
            &file,
            "options.ini",
            PushOptions {
                dry_run: true,
                ..restore()
            },
        )
        .await
        .unwrap();
    assert!(preview.dry_run && preview.manifest_checked);
    assert_eq!(s.writes.get(), 0);
    let restored = w.push(&file, "options.ini", restore()).await.unwrap();
    assert!(restored.verified && restored.manifest_checked);
    assert_eq!(s.content(TARGET), OLD);
}

#[tokio::test]
async fn invalid_destinations_busy_and_unknown_versions_block_uploads() {
    let dir = tempfile::tempdir().unwrap();
    let file = dir.path().join("new.ini");
    std::fs::write(&file, NEW).unwrap();
    for (fault, kind) in [
        (Fault::Symlink, Kind::Conflict),
        (Fault::Busy, Kind::Conflict),
        (Fault::ReadOnly, Kind::Service),
    ] {
        let (s, w) = Service::setup(fault, false).await;
        assert_eq!(
            w.push(&file, "options.ini", PushOptions::default())
                .await
                .unwrap_err()
                .kind,
            kind
        );
        assert_eq!(s.writes.get(), 0);
    }
    let service = Service::default();
    let w = Workspace::connect(service, Root::new("/data/missing/project").unwrap())
        .await
        .unwrap();
    assert_eq!(
        w.push(
            &file,
            "options.ini",
            PushOptions {
                mkdir: true,
                ..Default::default()
            }
        )
        .await
        .unwrap_err()
        .kind,
        Kind::Conflict
    );
}
