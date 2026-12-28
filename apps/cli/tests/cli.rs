//! 以独立进程检查用户看到的结果。仅在回环地址模拟 WFM 的只读接口。
use flate2::{Compression, write::GzEncoder};
use serde_json::Value;
use std::io::{BufRead, BufReader, Write};
use std::net::TcpListener;
use std::process::Command;
use std::sync::mpsc;
use std::thread;
use std::time::Duration;

fn cli() -> Command {
    let mut c = Command::new(env!("CARGO_BIN_EXE_pslink"));
    for key in [
        "PSLINK_CONFIG",
        "PSLINK_HOST",
        "PSLINK_ROOT",
        "PSLINK_PORT",
        "HTTP_PROXY",
        "ALL_PROXY",
    ] {
        c.env_remove(key);
    }
    c.arg("--json");
    c
}

fn result(c: &mut Command, code: i32) -> Value {
    let out = c.output().unwrap();
    assert_eq!(
        out.status.code(),
        Some(code),
        "{}",
        String::from_utf8_lossy(&out.stdout)
    );
    assert!(
        out.stderr.is_empty(),
        "{}",
        String::from_utf8_lossy(&out.stderr)
    );
    let json: Value = serde_json::from_slice(&out.stdout).unwrap();
    assert_eq!(json["ok"], code == 0);
    if code != 0 {
        assert_eq!(json["exit_code"], code);
    }
    json
}

#[test]
fn rejects_bad_input_before_contacting_the_service() {
    for args in [
        vec!["status"],
        vec!["--host", "203.0.113.1", "status"],
        vec!["--host", "127.0.0.1", "ls", "../other"],
        vec!["--host", "127.0.0.1", "push", "foo", "save/b"],
        vec![
            "--host",
            "127.0.0.1",
            "push",
            "foo",
            "a",
            "--replace-text",
            "abc",
        ],
        vec!["--host", "127.0.0.1", "push", "foo", "a", "--backup", "b"],
        vec!["--host", "127.0.0.1", "--port", "0", "status"],
    ] {
        assert_eq!(result(cli().args(args), 2)["error"]["kind"], "input");
    }
}

#[test]
fn invalid_config_does_not_echo_file_contents() {
    let dir = tempfile::tempdir().unwrap();
    let config = dir.path().join("bad.toml");
    std::fs::write(&config, "unknown_key = 'private-test-value'").unwrap();
    let v = result(cli().arg("--config").arg(config).arg("status"), 2);
    assert!(!v.to_string().contains("private-test-value"));
}

struct Server {
    port: u16,
    end: mpsc::Sender<()>,
    handle: thread::JoinHandle<Vec<String>>,
}

impl Server {
    fn new(version: &'static str, redirect: bool) -> Self {
        let sock = TcpListener::bind("127.0.0.1:0").unwrap();
        let port = sock.local_addr().unwrap().port();
        sock.set_nonblocking(true).unwrap();
        let (end, rx) = mpsc::channel();
        let handle = thread::spawn(move || {
            let mut requests = vec![];
            loop {
                let (mut client, _) = match sock.accept() {
                    Ok(v) => v,
                    Err(e) if e.kind() == std::io::ErrorKind::WouldBlock => {
                        if rx.recv_timeout(Duration::from_millis(3))
                            != Err(mpsc::RecvTimeoutError::Timeout)
                        {
                            break;
                        }
                        continue;
                    }
                    Err(e) => panic!("{e}"),
                };
                client.set_nonblocking(false).unwrap();
                client
                    .set_read_timeout(Some(Duration::from_secs(3)))
                    .unwrap();
                let mut lines = BufReader::new(&client).lines();
                let request = lines.next().unwrap().unwrap();
                let mut terms = request.split_whitespace();
                assert_eq!(terms.next(), Some("GET"));
                let route = terms.next().unwrap();
                requests.push(route.to_string());
                for line in lines {
                    if line.unwrap().is_empty() {
                        break;
                    }
                }
                if redirect && route == "/" {
                    write!(client,"HTTP/1.1 302 Found\r\nLocation: /wrong\r\nContent-Length: 0\r\nConnection: close\r\n\r\n").unwrap();
                    continue;
                }
                let body = match route {
                    "/" => "<title>PS5 Web File Manager</title>".into(),
                    "/main.js" => format!("const APP_VERSION = \"{version}\";"),
                    "/api/tasks" => r#"{"ok":true,"tasks":[]}"#.into(),
                    "/api/list?path=%2Fdata" => r#"{"ok":true,"path":"/data","entries":[]}"#.into(),
                    other => panic!("未允许的请求 {other}"),
                };
                let mut enc = GzEncoder::new(Vec::new(), Compression::fast());
                enc.write_all(body.as_bytes()).unwrap();
                let body = enc.finish().unwrap();
                write!(client,"HTTP/1.1 200 OK\r\nContent-Encoding: gzip\r\nContent-Length: {}\r\nConnection: close\r\n\r\n",body.len()).unwrap();
                client.write_all(&body).unwrap();
            }
            requests
        });
        Self { port, end, handle }
    }
    fn finish(self) -> Vec<String> {
        self.end.send(()).unwrap();
        self.handle.join().unwrap()
    }
}

#[test]
fn compressed_doctor_is_read_only_and_respects_precedence() {
    let server = Server::new("v1.18", false);
    let dir = tempfile::tempdir().unwrap();
    let cfg = dir.path().join("lab.local.toml");
    std::fs::write(
        &cfg,
        format!(
            "host='127.0.0.1'\nport={}\nroot='/data/config'\n",
            server.port
        ),
    )
    .unwrap();
    let data = result(
        cli()
            .env("PSLINK_CONFIG", cfg)
            .env("PSLINK_ROOT", "/data/env")
            .env("HTTP_PROXY", "http://127.0.0.1:1")
            .args(["doctor", "--root", "/data/cli"]),
        0,
    );
    assert_eq!(data["result"]["root"], "/data/cli");
    assert_eq!(data["result"]["health"]["version"], "v1.18");
    assert_eq!(data["result"]["directory_exists"], false);
    assert_eq!(data["result"]["missing_dirs"][0], "/data/cli");
    assert_eq!(
        server.finish(),
        ["/", "/main.js", "/api/tasks", "/api/list?path=%2Fdata"]
    );
}

#[test]
fn untested_versions_refuse_writes() {
    let server = Server::new("v99.0", false);
    let data = result(
        cli()
            .env("PSLINK_HOST", "127.0.0.1")
            .env("PSLINK_PORT", server.port.to_string())
            .args(["push", "x", "y"]),
        6,
    );
    assert_eq!(data["error"]["kind"], "service");
    assert_eq!(server.finish(), ["/", "/main.js", "/api/tasks"]);
}

#[test]
fn refuses_redirects() {
    let server = Server::new("v1.18", true);
    result(
        cli().args([
            "status",
            "--host",
            "127.0.0.1",
            "--port",
            &server.port.to_string(),
        ]),
        6,
    );
    assert_eq!(server.finish(), ["/"]);
}
