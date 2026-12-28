use clap::{Parser, Subcommand};
use pslink_core::{Error, Kind, PushOptions, Report, Result, Root, Workspace};
use pslink_wfm::Wfm;
use serde::Deserialize;
use serde_json::{Value, json};
use std::{net::Ipv4Addr, path::PathBuf, process::ExitCode};

#[derive(Parser)]
#[command(
    name = "pslink",
    version,
    about = "PS5 Link · 局域网文件传输与备份",
    after_help = "远程路径相对于 --root。默认不覆盖文件，可用 push --dry-run 预览。\n示例：pslink --config lab.local.toml push notes.txt demo.txt --mkdir --dry-run"
)]
struct Cli {
    /// 主机的局域网 IPv4
    #[arg(long, env = "PSLINK_HOST", global = true)]
    host: Option<Ipv4Addr>,
    /// Web File Manager 端口（默认 8888）
    #[arg(long, env = "PSLINK_PORT", global = true)]
    port: Option<u16>,
    /// 远程工作目录（默认 /data/ps5-link）
    #[arg(long, env = "PSLINK_ROOT", global = true)]
    root: Option<String>,
    /// 控制请求和读取空闲超时，单位秒（默认 30）
    #[arg(long, global = true)]
    timeout: Option<u64>,
    /// 指定本机 TOML 配置文件，不自动加载当前目录中的文件
    #[arg(long, global = true, env = "PSLINK_CONFIG")]
    config: Option<PathBuf>,
    /// 输出可供脚本处理的 JSON
    #[arg(long, global = true)]
    json: bool,
    #[command(subcommand)]
    cmd: Cmd,
}

#[derive(Subcommand)]
enum Cmd {
    /// 检查文件服务、版本和任务占用情况
    Status,
    /// 只读检查工作目录与传输条件
    Doctor,
    /// 列出工作目录或相对路径下的文件
    Ls {
        #[arg(default_value = ".")]
        directory: String,
    },
    /// 下载文件并生成 SHA-256 清单，拒绝覆盖本地文件
    Pull { remote: String, local: PathBuf },
    /// 上传单文件，默认仅新增，校验暂存文件与最终目标
    Push {
        local: PathBuf,
        remote: String,
        /// 创建所需的工作目录和下级目录
        #[arg(long, conflicts_with = "replace_text")]
        mkdir: bool,
        /// 仅预览，不创建目录、备份或上传
        #[arg(long)]
        dry_run: bool,
        /// 还原前核对本地 .pslink.json 清单中的相对路径、大小和 SHA-256
        #[arg(long)]
        restore: bool,
        /// 仅限 UTF-8 配置，传入替换前远端内容的 SHA-256
        #[arg(long, value_name = "OLD_SHA256", requires = "backup")]
        replace_text: Option<String>,
        /// 替换前保存旧文件的本地新路径
        #[arg(long, value_name = "FILE", requires = "replace_text")]
        backup: Option<PathBuf>,
    },
    /// 对比本地和远程文件的字节数及 SHA-256
    Verify { local: PathBuf, remote: String },
}

impl Cmd {
    fn name(&self) -> &'static str {
        match self {
            Self::Status => "status",
            Self::Doctor => "doctor",
            Self::Ls { .. } => "ls",
            Self::Pull { .. } => "pull",
            Self::Push { .. } => "push",
            Self::Verify { .. } => "verify",
        }
    }
}

#[derive(Default, Deserialize)]
#[serde(deny_unknown_fields)]
struct Settings {
    host: Option<Ipv4Addr>,
    port: Option<u16>,
    root: Option<String>,
    timeout: Option<u64>,
}

fn read_settings(cli: &Cli) -> Result<Settings> {
    let Some(file) = &cli.config else {
        return Ok(Settings::default());
    };
    let text = std::fs::read_to_string(file)
        .map_err(|e| Error::input(format!("读取配置 {} 失败：{e}", file.display())))?;
    toml::from_str(&text).map_err(|e: toml::de::Error| {
        Error::input(format!(
            "TOML 配置无效（{}），请核对 host、port、root 和 timeout",
            e.span()
                .map(|s| format!("字节位置 {}", s.start))
                .unwrap_or_else(|| "格式错误".into())
        ))
    })
}

fn render(r: Report) -> (Value, String) {
    let title = match (r.dry_run, r.action) {
        (_, "unchanged") => "内容已相同，未写入",
        (true, "replace_text") => "预览 · 备份并替换文本",
        (true, _) => "预览 · 新建文件",
        (false, "create") => "上传完成，暂存和目标均已校验",
        (false, "replace_text") => "文本已替换，回读一致",
        (false, "pull") => "下载完成，两次读取和本地文件均一致",
        _ => "校验一致",
    };
    let mut msg = format!(
        "{}\n远程    {}\n本地    {}\n字节    {}\nSHA-256 {}",
        title,
        r.remote,
        r.local.display(),
        r.content.bytes,
        r.content.sha256
    );
    if r.manifest_checked {
        msg += &format!("\n已核对  {}.pslink.json", r.local.display());
    }
    if !r.create_dirs.is_empty() {
        msg += &format!("\n目录    {}", r.create_dirs.join(", "));
    }
    if let Some(old) = &r.previous_sha256 {
        msg += &format!("\n原哈希  {old}");
    }
    if let Some(backup) = &r.backup {
        msg += &format!("\n备份    {}", backup.display());
    }
    if r.action == "pull" {
        msg += &format!("\n清单    {}.pslink.json", r.local.display());
    }
    (json!(r), msg)
}

async fn execute(cli: Cli) -> Result<(Value, String)> {
    let cfg = read_settings(&cli)?;
    let host = cli
        .host
        .or(cfg.host)
        .ok_or_else(|| Error::input("请使用 --host、PSLINK_HOST 或 --config 指定主机"))?;
    let port = cli.port.or(cfg.port).unwrap_or(8888);
    let secs = cli.timeout.or(cfg.timeout).unwrap_or(30);
    let root = Root::new(
        &cli.root
            .or(cfg.root)
            .unwrap_or_else(|| "/data/ps5-link".into()),
    )?;
    // 先在本地校验用户路径，再连接设备。
    match &cli.cmd {
        Cmd::Push { remote, .. } => {
            root.writable(remote)?;
        }
        Cmd::Pull { remote, .. } | Cmd::Verify { remote, .. } => {
            root.join(remote, false)?;
        }
        Cmd::Ls { directory } => {
            root.join(directory, true)?;
        }
        _ => (),
    }
    let writable = root.writable("example.txt").is_ok();
    let base = root.path().to_owned();
    let w = Workspace::connect(Wfm::new(host, port, secs)?, root).await?;
    match cli.cmd {
        Cmd::Status | Cmd::Doctor => {
            let h = w.health();
            let endpoint = format!("{host}:{port}");
            let mut out =
                json!({"endpoint":endpoint,"service":"Web File Manager","health":h,"root":base});
            let mut display = format!(
                "Web File Manager {} · {endpoint}\n任务    {}\n工作区  {base}",
                h.version,
                if h.busy { "忙碌" } else { "空闲" }
            );
            if !h.write_supported {
                display.push_str("\n未验证此版本，已禁用写入");
            }
            if matches!(cli.cmd, Cmd::Doctor) {
                let missing = w.doctor().await?;
                let ready = missing.is_empty();
                let can_push = h.write_supported && !h.busy && writable && missing.len() <= 1;
                out["directory_exists"] = json!(ready);
                out["missing_dirs"] = json!(missing);
                out["transfer_idle"] = json!(!h.busy);
                out["create_candidate"] = json!(can_push);
                display.push_str(if ready {
                    "\n目录    可读取"
                } else {
                    if missing.len() > 1 {
                        "\n目录    上级目录不存在，不能在工作区外建目录"
                    } else if can_push {
                        "\n目录    尚未创建，可用 push --mkdir 创建"
                    } else {
                        "\n目录    尚未创建"
                    }
                });
                display.push_str("\n检查    只读，未测试写入权限");
                if !can_push {
                    display.push_str("\n写入    当前不可用");
                }
            }
            Ok((out, display))
        }
        Cmd::Ls { directory } => {
            let entries = w.list(&directory).await?;
            let mut msg = format!("{base} · {} 项", entries.len());
            for e in &entries {
                let name = e.name.escape_debug();
                msg += &format!("\n{} {:>12}  {}", e.kind, e.size, name);
            }
            Ok((
                json!({"root":base,"directory":directory,"entries":entries}),
                msg,
            ))
        }
        Cmd::Push {
            local,
            remote,
            mkdir,
            dry_run,
            restore,
            replace_text,
            backup,
        } => Ok(render(
            w.push(
                &local,
                &remote,
                PushOptions {
                    mkdir,
                    dry_run,
                    restore,
                    expected_sha256: replace_text.as_deref(),
                    backup: backup.as_deref(),
                },
            )
            .await?,
        )),
        Cmd::Pull { remote, local } => Ok(render(w.pull(&remote, &local).await?)),
        Cmd::Verify { local, remote } => Ok(render(w.verify(&local, &remote).await?)),
    }
}

fn fail(cmd: &str, as_json: bool, e: Error) -> ExitCode {
    if as_json {
        println!(
            "{}",
            json!({"ok":false,"command":cmd,"error":e,"exit_code":e.kind as u8})
        );
    } else {
        eprintln!("pslink [{:?}] {}", e.kind, e.message);
        if e.kind == Kind::Unknown {
            eprintln!("结果待核对，请检查目标状态后再执行其他写入。");
        }
    }
    ExitCode::from(e.kind as u8)
}

#[tokio::main(flavor = "current_thread")]
async fn main() -> ExitCode {
    let cli = match Cli::try_parse() {
        Ok(cli) => cli,
        Err(e) if e.use_stderr() && std::env::args_os().any(|a| a == "--json") => {
            return fail("parse", true, Error::input(e.to_string()));
        }
        Err(e) => e.exit(),
    };
    let cmd = cli.cmd.name();
    let as_json = cli.json;
    match execute(cli).await {
        Ok((result, text)) => {
            if as_json {
                println!("{}", json!({"ok":true,"command":cmd,"result":result}));
            } else {
                println!("{text}");
            }
            ExitCode::SUCCESS
        }
        Err(e) => fail(cmd, as_json, e),
    }
}
