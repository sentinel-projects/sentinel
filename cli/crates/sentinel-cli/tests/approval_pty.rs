#![cfg(unix)]
// #80: the terminal approval prompt must keep consuming daemon events. stdin is a real PTY so
// the CLI takes its interactive path; the mock daemon drives the run.
use serde_json::{Value, json};
use std::{
    fs::File,
    io::{BufRead, BufReader, Write},
    os::fd::{FromRawFd, OwnedFd},
    os::unix::net::UnixListener,
    process::{Command, Stdio},
    sync::mpsc,
    time::{Duration, Instant},
};

unsafe extern "C" {
    fn openpty(
        master: *mut i32,
        slave: *mut i32,
        name: *mut std::ffi::c_char,
        termp: *const std::ffi::c_void,
        winp: *const std::ffi::c_void,
    ) -> i32;
}

fn pty() -> (OwnedFd, OwnedFd) {
    let (mut master, mut slave) = (-1, -1);
    let rc = unsafe {
        openpty(
            &mut master,
            &mut slave,
            std::ptr::null_mut(),
            std::ptr::null(),
            std::ptr::null(),
        )
    };
    assert_eq!(rc, 0, "openpty failed");
    unsafe { (OwnedFd::from_raw_fd(master), OwnedFd::from_raw_fd(slave)) }
}

fn envelope(kind: &str, id: &Value, name: &str, payload: Value) -> String {
    json!({"version":{"major":1,"minor":1},"type":kind,"id":id,"name":name,"payload":payload})
        .to_string()
}

/// Runs `sentinel agent` against a mock daemon. After the approval prompt the daemon waits
/// `answer_window`; if the client answers in time it finishes with `on_answer(allow)`,
/// otherwise it sends `run.failed` without any user input.
fn run_scenario(typed: Option<&str>) -> (Option<i32>, String, Option<bool>) {
    let root = std::env::temp_dir().join(format!(
        "sentinel-approval-pty-{}-{}",
        std::process::id(),
        typed.is_some()
    ));
    let _ = std::fs::remove_dir_all(&root);
    std::fs::create_dir_all(&root).unwrap();
    let path = root.join("daemon.sock");
    let listener = UnixListener::bind(&path).unwrap();
    let (answer_tx, answer_rx) = mpsc::channel::<Option<bool>>();
    let server = std::thread::spawn(move || {
        let (mut stream, _) = listener.accept().unwrap();
        let mut reader = BufReader::new(stream.try_clone().unwrap());
        let next = |reader: &mut BufReader<_>| -> Option<Value> {
            let mut line = String::new();
            match reader.read_line(&mut line) {
                Ok(0) | Err(_) => None,
                Ok(_) => serde_json::from_str(&line).ok(),
            }
        };
        for _ in 0..3 {
            let request = next(&mut reader).unwrap();
            let payload = match request["name"].as_str().unwrap() {
                "hello" => json!({"major":1,"minor":1,"daemon_version":"test","capabilities":[]}),
                "session.create" => {
                    json!({"session_id":"session","type":"conversation","created_at":"test"})
                }
                "agent.start" => json!({"run_id":"run","session_id":"session"}),
                other => panic!("unexpected command {other}"),
            };
            writeln!(
                stream,
                "{}",
                envelope(
                    "response",
                    &request["id"],
                    request["name"].as_str().unwrap(),
                    payload
                )
            )
            .unwrap();
        }
        writeln!(stream, "{}", envelope("event", &json!(""), "approval.requested",
            json!({"run_id":"run","session_id":"session","approval_id":"a1","tool":"file.write","detail":"","risk":2,"resources":["x"]}))).unwrap();
        stream
            .set_read_timeout(Some(Duration::from_millis(1500)))
            .unwrap();
        let answered = next(&mut reader);
        let allow = answered.as_ref().map(|r| {
            assert_eq!(r["name"], "approval.respond");
            r["payload"]["allow"].as_bool().unwrap()
        });
        if let Some(request) = &answered {
            writeln!(
                stream,
                "{}",
                envelope(
                    "response",
                    &request["id"],
                    "approval.respond",
                    json!({"accepted":true})
                )
            )
            .unwrap();
            writeln!(
                stream,
                "{}",
                envelope(
                    "event",
                    &json!(""),
                    "run.completed",
                    json!({"run_id":"run","session_id":"session","text":"DONE","state":"completed"})
                )
            )
            .unwrap();
        } else {
            // No input: the daemon fails the run on its own (expiry, external cancel, ...).
            writeln!(stream, "{}", envelope("event", &json!(""), "run.failed",
                json!({"run_id":"run","session_id":"session","text":"","detail":"approval expired","state":"failed"}))).unwrap();
        }
        answer_tx.send(allow).unwrap();
        // Keep the transport open like the real daemon until the client closes it.
        stream
            .set_read_timeout(Some(Duration::from_secs(10)))
            .unwrap();
        let _ = next(&mut reader);
    });
    let (master, slave) = pty();
    let mut child = Command::new(env!("CARGO_BIN_EXE_sentinel"))
        .arg("--socket")
        .arg(&path)
        .args(["agent", "write a file"])
        .stdin(Stdio::from(slave))
        .stdout(Stdio::piped())
        .stderr(Stdio::piped())
        .spawn()
        .unwrap();
    let mut keyboard = File::from(master);
    if let Some(text) = typed {
        std::thread::sleep(Duration::from_millis(300));
        keyboard.write_all(text.as_bytes()).unwrap();
    }
    let deadline = Instant::now() + Duration::from_secs(8);
    let status = loop {
        if let Some(status) = child.try_wait().unwrap() {
            break Some(status);
        }
        if Instant::now() > deadline {
            child.kill().unwrap();
            let _ = child.wait();
            break None;
        }
        std::thread::sleep(Duration::from_millis(20));
    };
    let mut stderr = String::new();
    std::io::Read::read_to_string(child.stderr.as_mut().unwrap(), &mut stderr).unwrap();
    let allow = answer_rx
        .recv_timeout(Duration::from_secs(5))
        .ok()
        .flatten();
    drop(keyboard);
    let _ = server.join();
    let _ = std::fs::remove_dir_all(root);
    (status.and_then(|s| s.code()), stderr, allow)
}

#[test]
fn terminal_event_dismisses_open_prompt_without_input() {
    let (code, stderr, allow) = run_scenario(None);
    let code = code.unwrap_or_else(|| panic!("CLI stayed at the prompt; stderr: {stderr}"));
    assert_ne!(code, 0, "a failed run must not exit successfully");
    assert!(allow.is_none());
    assert!(stderr.contains("Allow? [y/N]"), "{stderr}");
    assert!(stderr.contains("Approval is no longer pending"), "{stderr}");
}

#[test]
fn typed_answer_is_sent_and_run_completes() {
    let (code, stderr, allow) = run_scenario(Some("y\n"));
    assert_eq!(allow, Some(true), "{stderr}");
    assert_eq!(code, Some(0), "{stderr}");
}

/// Two approvals; input typed after the first answer but before the second prompt must not
/// answer the second one (review finding: stale line already read by the reader thread).
#[test]
fn input_typed_before_a_prompt_never_answers_it() {
    let root = std::env::temp_dir().join(format!("sentinel-approval-stale-{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&root);
    std::fs::create_dir_all(&root).unwrap();
    let path = root.join("daemon.sock");
    let listener = UnixListener::bind(&path).unwrap();
    let (answers_tx, answers_rx) = mpsc::channel::<Vec<(String, bool)>>();
    let server = std::thread::spawn(move || {
        let (mut stream, _) = listener.accept().unwrap();
        let mut reader = BufReader::new(stream.try_clone().unwrap());
        let next = |reader: &mut BufReader<_>| -> Option<Value> {
            let mut line = String::new();
            match reader.read_line(&mut line) {
                Ok(0) | Err(_) => None,
                Ok(_) => serde_json::from_str(&line).ok(),
            }
        };
        for _ in 0..3 {
            let request = next(&mut reader).unwrap();
            let payload = match request["name"].as_str().unwrap() {
                "hello" => json!({"major":1,"minor":1,"daemon_version":"test","capabilities":[]}),
                "session.create" => {
                    json!({"session_id":"session","type":"conversation","created_at":"test"})
                }
                "agent.start" => json!({"run_id":"run","session_id":"session"}),
                other => panic!("unexpected command {other}"),
            };
            writeln!(
                stream,
                "{}",
                envelope(
                    "response",
                    &request["id"],
                    request["name"].as_str().unwrap(),
                    payload
                )
            )
            .unwrap();
        }
        let approval = |id: &str| {
            envelope(
                "event",
                &json!(""),
                "approval.requested",
                json!({"run_id":"run","session_id":"session","approval_id":id,"tool":"file.write","detail":"","risk":2,"resources":["x"]}),
            )
        };
        let mut answers = Vec::new();
        writeln!(stream, "{}", approval("first")).unwrap();
        stream
            .set_read_timeout(Some(Duration::from_secs(3)))
            .unwrap();
        if let Some(request) = next(&mut reader) {
            answers.push((
                request["payload"]["approval_id"]
                    .as_str()
                    .unwrap()
                    .to_owned(),
                request["payload"]["allow"].as_bool().unwrap(),
            ));
            writeln!(
                stream,
                "{}",
                envelope(
                    "response",
                    &request["id"],
                    "approval.respond",
                    json!({"accepted":true})
                )
            )
            .unwrap();
        }
        // The test types a stale "y" during this gap, before the second prompt exists.
        std::thread::sleep(Duration::from_millis(900));
        writeln!(stream, "{}", approval("second")).unwrap();
        stream
            .set_read_timeout(Some(Duration::from_millis(1500)))
            .unwrap();
        if let Some(request) = next(&mut reader) {
            answers.push((
                request["payload"]["approval_id"]
                    .as_str()
                    .unwrap()
                    .to_owned(),
                request["payload"]["allow"].as_bool().unwrap(),
            ));
            writeln!(
                stream,
                "{}",
                envelope(
                    "response",
                    &request["id"],
                    "approval.respond",
                    json!({"accepted":true})
                )
            )
            .unwrap();
        }
        writeln!(stream, "{}", envelope("event", &json!(""), "run.failed",
            json!({"run_id":"run","session_id":"session","text":"","detail":"approval expired","state":"failed"}))).unwrap();
        answers_tx.send(answers).unwrap();
        stream
            .set_read_timeout(Some(Duration::from_secs(10)))
            .unwrap();
        let _ = next(&mut reader);
    });
    let (master, slave) = pty();
    let mut child = Command::new(env!("CARGO_BIN_EXE_sentinel"))
        .arg("--socket")
        .arg(&path)
        .args(["agent", "write a file"])
        .stdin(Stdio::from(slave))
        .stdout(Stdio::piped())
        .stderr(Stdio::piped())
        .spawn()
        .unwrap();
    let mut keyboard = File::from(master);
    std::thread::sleep(Duration::from_millis(400));
    keyboard.write_all(b"n\n").unwrap(); // answers "first"
    std::thread::sleep(Duration::from_millis(300));
    // A burst of stale lines typed before "second" is shown; with a bounded reader channel
    // the last ones were read only after the prompt appeared and answered it.
    keyboard.write_all(b"y\ny\ny\ny\ny\ny\n").unwrap();
    let answers = answers_rx.recv_timeout(Duration::from_secs(10)).unwrap();
    let deadline = Instant::now() + Duration::from_secs(8);
    while child.try_wait().unwrap().is_none() && Instant::now() < deadline {
        std::thread::sleep(Duration::from_millis(20));
    }
    let _ = child.kill();
    let _ = child.wait();
    drop(keyboard);
    let _ = server.join();
    let _ = std::fs::remove_dir_all(root);
    assert_eq!(
        answers,
        vec![("first".to_owned(), false)],
        "stale input answered the second approval"
    );
}

/// `model pull` on a terminal asks first. The socket does not exist, so an accepted pull
/// fails to connect (exit 3) while a declined one never tries (exit 130, cancelled).
fn pull_with_answer(typed: &str) -> (Option<i32>, String) {
    // stdin and stderr are both the PTY, as in a real terminal; the prompt is read back
    // from the master side.
    let (master, slave) = pty();
    let mut child = Command::new(env!("CARGO_BIN_EXE_sentinel"))
        .args(["--socket", "/nonexistent/sentinel-pull-pty.sock"])
        .args(["model", "pull", "llama3"])
        .stdin(Stdio::from(slave.try_clone().unwrap()))
        .stdout(Stdio::piped())
        .stderr(Stdio::from(slave))
        .spawn()
        .unwrap();
    let mut keyboard = File::from(master);
    let mut screen = keyboard.try_clone().unwrap();
    let (screen_tx, screen_rx) = mpsc::channel::<String>();
    std::thread::spawn(move || {
        let mut buffer = [0u8; 512];
        // Reading fails with EIO once the child has exited and closed the PTY.
        while let Ok(n) = std::io::Read::read(&mut screen, &mut buffer) {
            if n == 0
                || screen_tx
                    .send(String::from_utf8_lossy(&buffer[..n]).into())
                    .is_err()
            {
                break;
            }
        }
    });
    std::thread::sleep(Duration::from_millis(300));
    keyboard.write_all(typed.as_bytes()).unwrap();
    let deadline = Instant::now() + Duration::from_secs(8);
    let status = loop {
        if let Some(status) = child.try_wait().unwrap() {
            break Some(status);
        }
        if Instant::now() > deadline {
            child.kill().unwrap();
            let _ = child.wait();
            break None;
        }
        std::thread::sleep(Duration::from_millis(20));
    };
    std::thread::sleep(Duration::from_millis(100));
    let output: String = screen_rx.try_iter().collect();
    drop(keyboard);
    (status.and_then(|s| s.code()), output)
}

#[test]
fn model_pull_prompt_declined_never_connects() {
    let (code, stderr) = pull_with_answer("n\n");
    assert!(stderr.contains("[y/N]"), "{stderr}");
    assert_eq!(code, Some(130), "{stderr}");
}

#[test]
fn model_pull_prompt_accepted_proceeds_to_daemon() {
    let (code, stderr) = pull_with_answer("y\n");
    assert!(stderr.contains("[y/N]"), "{stderr}");
    assert_eq!(code, Some(3), "{stderr}");
}

/// A terminal stdin with a redirected stderr would hide the prompt; require --yes instead.
#[test]
fn model_pull_with_redirected_stderr_requires_yes() {
    let (_master, slave) = pty();
    let result = Command::new(env!("CARGO_BIN_EXE_sentinel"))
        .args(["--socket", "/nonexistent/sentinel-pull-pty.sock"])
        .args(["model", "pull", "llama3"])
        .stdin(Stdio::from(slave))
        .output()
        .unwrap();
    assert_eq!(result.status.code(), Some(2));
    assert!(String::from_utf8_lossy(&result.stderr).contains("--yes"));
}
