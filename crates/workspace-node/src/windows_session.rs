//! Windows Session 0 service helpers: run interactive-user commands (`exec`) under
//! the signed-in user's token rather than `NT AUTHORITY\SYSTEM`, and locate the
//! owner's profile directory when the node runs as a machine service.
use std::collections::BTreeMap;

pub use agent_workspace_pty::windows_session::{build_windows_command_line, quote_windows_arg};

/// Merge a UTF-16 Windows environment block (`K=V\0K2=V2\0\0`) with explicit overrides,
/// returning a properly sorted double-NUL-terminated UTF-16 block for `CreateProcessAsUserW`.
pub fn merge_utf16_env_block(
    base_entries: &[(String, String)],
    overrides: &BTreeMap<String, String>,
) -> Vec<u16> {
    let mut merged: BTreeMap<String, (String, String)> = BTreeMap::new();
    for (key, value) in base_entries {
        if !key.is_empty() {
            merged.insert(key.to_ascii_uppercase(), (key.clone(), value.clone()));
        }
    }
    for (key, value) in overrides {
        if !key.is_empty() {
            merged.insert(key.to_ascii_uppercase(), (key.clone(), value.clone()));
        }
    }
    let mut out = Vec::new();
    for (_, (key, value)) in merged {
        out.extend(key.encode_utf16());
        out.push(b'=' as u16);
        out.extend(value.encode_utf16());
        out.push(0);
    }
    if out.is_empty() {
        out.push(0);
    }
    out.push(0);
    out
}

#[cfg(not(windows))]
pub fn is_service_session() -> bool {
    false
}

#[cfg(windows)]
pub use agent_workspace_pty::windows_session::{
    active_user_session, owner_profile_dir, restore_owner_tray,
};
#[cfg(windows)]
pub use native::{execute_as_user, is_service_session, run_exec_worker};

// The worker and the service run in different Windows sessions. Only one validated
// request crosses the local pipe. The service assigns the real job ID and accepts
// only bounded output and a terminal result from the user process.
#[cfg(any(windows, test))]
mod transport {
    use agent_workspace_runtime::protocol::{ExecRequest, MAX_FRAME, MAX_OUTPUT, Outcome, Wire};
    use anyhow::{Context, Result, bail, ensure};
    use base64::{Engine as _, engine::general_purpose::STANDARD};
    use serde::{Serialize, de::DeserializeOwned};
    use tokio::{
        io::{AsyncRead, AsyncReadExt, AsyncWrite, AsyncWriteExt},
        sync::mpsc,
    };
    use tokio_util::sync::CancellationToken;

    async fn read<T: DeserializeOwned>(pipe: &mut (impl AsyncRead + Unpin)) -> Result<T> {
        let len = pipe.read_u32().await? as usize;
        ensure!(
            (1..=MAX_FRAME).contains(&len),
            "invalid Windows exec frame size"
        );
        let mut bytes = vec![0u8; len];
        pipe.read_exact(&mut bytes).await?;
        Ok(serde_json::from_slice(&bytes)?)
    }

    async fn write(pipe: &mut (impl AsyncWrite + Unpin), value: &impl Serialize) -> Result<()> {
        let bytes = serde_json::to_vec(value)?;
        ensure!(bytes.len() <= MAX_FRAME, "Windows exec frame too large");
        pipe.write_u32(bytes.len() as u32).await?;
        pipe.write_all(&bytes).await?;
        Ok(())
    }

    pub(super) async fn exchange(
        pipe: &mut (impl AsyncRead + AsyncWrite + Unpin),
        id: &str,
        request: &ExecRequest,
        tx: mpsc::Sender<Wire>,
    ) -> Result<(Option<i32>, Outcome)> {
        write(pipe, request).await?;
        let mut remaining = MAX_OUTPUT + 1;
        loop {
            match read::<Wire>(pipe).await? {
                Wire::Output { stream, data, .. } => {
                    let count = STANDARD.decode(&data)?.len();
                    ensure!(
                        count > 0 && count <= remaining,
                        "invalid worker output size"
                    );
                    remaining -= count;
                    tx.send(Wire::Output {
                        id: id.into(),
                        stream,
                        data,
                    })
                    .await
                    .context("output channel closed")?;
                }
                Wire::Finished {
                    exit_code,
                    outcome,
                    error,
                    ..
                } => {
                    if let Some(error) = error {
                        bail!("{error}");
                    }
                    ensure!(
                        matches!(
                            outcome,
                            Outcome::Exited | Outcome::TimedOut | Outcome::Cancelled
                        ),
                        "invalid worker outcome"
                    );
                    return Ok((exit_code, outcome));
                }
                _ => bail!("unexpected Windows exec message"),
            }
        }
    }

    pub(super) async fn serve(pipe: &mut (impl AsyncRead + AsyncWrite + Unpin)) -> Result<()> {
        let request: ExecRequest = read(pipe).await?;
        request.validate()?;
        let (tx, mut rx) = mpsc::channel(8);
        // Dropping execute on disconnect also drops its kill-on-close process tree.
        let execute = crate::node::execute(String::new(), request, CancellationToken::new(), tx);
        let (mut reader, mut writer) = tokio::io::split(pipe);
        let forward = async {
            while let Some(message) = rx.recv().await {
                write(&mut writer, &message).await?;
            }
            Ok::<_, anyhow::Error>(())
        };
        tokio::select! {
            _ = reader.read_u8() => return Ok(()),
            (_, result) = async { tokio::join!(execute, forward) } => result?,
        }
        // The server end must stay open until the caller consumes the final frame.
        let _ = tokio::time::timeout(std::time::Duration::from_secs(2), reader.read_u8()).await;
        Ok(())
    }
}

#[cfg(windows)]
mod native {
    use super::transport;
    use agent_workspace_pty::windows_session::SignedInUser;
    use agent_workspace_runtime::protocol::{ExecRequest, Outcome, Wire};
    use anyhow::{Context, Result, ensure};
    use std::{
        os::windows::io::{AsRawHandle, OwnedHandle},
        time::Duration,
    };
    use tokio::{
        net::windows::named_pipe::{ClientOptions, NamedPipeClient, ServerOptions},
        sync::mpsc,
        time::{sleep, timeout},
    };
    use tokio_util::sync::CancellationToken;
    use uuid::Uuid;
    use windows_sys::Win32::{
        Foundation::WAIT_TIMEOUT,
        Storage::FileSystem::SECURITY_ANONYMOUS,
        System::{
            Pipes::{
                GetNamedPipeClientProcessId, GetNamedPipeClientSessionId,
                GetNamedPipeServerProcessId,
            },
            RemoteDesktop::ProcessIdToSessionId,
            Threading::WaitForSingleObject,
        },
    };

    const START_TIMEOUT: Duration = Duration::from_secs(10);

    pub fn is_service_session() -> bool {
        let mut session = 0;
        std::env::var_os(cranibox_desktop::WINDOWS_SERVICE_ENV).is_some()
            || unsafe { ProcessIdToSessionId(std::process::id(), &mut session) } == 0
            || session == 0
    }

    fn pipe_name(ticket: Uuid) -> String {
        format!(r"\\.\pipe\CraniBox.exec.{ticket}")
    }

    async fn connect_worker(
        ticket: Uuid,
        child: &OwnedHandle,
        pid: u32,
    ) -> Result<NamedPipeClient> {
        let name = pipe_name(ticket);
        loop {
            // The server belongs to the user. Prevent it from impersonating SYSTEM.
            match ClientOptions::new()
                .security_qos_flags(SECURITY_ANONYMOUS)
                .open(&name)
            {
                Ok(pipe) => {
                    let mut server = 0;
                    ensure!(
                        unsafe { GetNamedPipeServerProcessId(pipe.as_raw_handle(), &mut server) }
                            != 0
                            && server == pid
                            && unsafe { WaitForSingleObject(child.as_raw_handle(), 0) }
                                == WAIT_TIMEOUT,
                        "unexpected Windows exec worker"
                    );
                    return Ok(pipe);
                }
                Err(error) if error.kind() == std::io::ErrorKind::NotFound => {
                    ensure!(
                        unsafe { WaitForSingleObject(child.as_raw_handle(), 0) } == WAIT_TIMEOUT,
                        "Windows exec worker exited during startup"
                    );
                    sleep(Duration::from_millis(20)).await;
                }
                Err(error) => return Err(error).context("connect to Windows exec worker"),
            }
        }
    }

    pub async fn execute_as_user(
        id: &str,
        request: ExecRequest,
        cancel: CancellationToken,
        tx: mpsc::Sender<Wire>,
    ) -> Result<(Option<i32>, Outcome)> {
        let ticket = Uuid::new_v4();
        let (child, pid) = SignedInUser::current()?.start_exec(ticket)?;
        let mut pipe = tokio::select! {
            _ = cancel.cancelled() => return Ok((None, Outcome::Cancelled)),
            result = timeout(START_TIMEOUT, connect_worker(ticket, &child, pid)) => {
                result.context("Windows exec worker startup timed out")??
            }
        };
        // The worker enforces the command deadline. Bound the IPC as well if it stalls.
        let deadline = Duration::from_secs(request.timeout_secs + 3);
        tokio::select! {
            biased;
            _ = cancel.cancelled() => Ok((None, Outcome::Cancelled)),
            result = transport::exchange(&mut pipe, id, &request, tx) => result,
            _ = sleep(deadline) => Ok((None, Outcome::TimedOut)),
        }
    }

    pub async fn run_exec_worker(ticket: Uuid, parent: u32) -> Result<()> {
        ensure!(
            !is_service_session(),
            "Windows exec worker needs a signed-in user"
        );
        let mut pipe = ServerOptions::new()
            .first_pipe_instance(true)
            .max_instances(1)
            .reject_remote_clients(true)
            .create(pipe_name(ticket))?;
        timeout(START_TIMEOUT, pipe.connect()).await??;
        let mut client = 0;
        let mut session = u32::MAX;
        let raw = pipe.as_raw_handle();
        ensure!(
            unsafe { GetNamedPipeClientProcessId(raw, &mut client) } != 0
                && client == parent
                && unsafe { GetNamedPipeClientSessionId(raw, &mut session) } != 0
                && session == 0,
            "expected the launching Windows service"
        );
        transport::serve(&mut pipe).await
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[cfg(unix)]
    #[tokio::test]
    async fn worker_relays_both_streams_and_preserves_the_job_id_and_exit_code() {
        use agent_workspace_runtime::protocol::{ExecRequest, Outcome, Stream, Wire};
        use base64::{Engine as _, engine::general_purpose::STANDARD};
        let request = ExecRequest {
            program: "/bin/sh".into(),
            args: vec![
                "-c".into(),
                r#"printf '%s' "$WORKER_MSG"; printf err >&2; exit 7"#.into(),
            ],
            env: BTreeMap::from([("WORKER_MSG".into(), "中文 path".into())]),
            cwd: None,
            timeout_secs: 3,
        };
        let (mut client, mut worker) = tokio::io::duplex(64);
        let task = tokio::spawn(async move { transport::serve(&mut worker).await });
        let (tx, mut rx) = tokio::sync::mpsc::channel(8);
        let outcome = transport::exchange(&mut client, "job-7", &request, tx)
            .await
            .unwrap();
        drop(client);
        task.await.unwrap().unwrap();
        assert_eq!(outcome, (Some(7), Outcome::Exited));
        let (mut stdout, mut stderr) = (Vec::new(), Vec::new());
        while let Some(Wire::Output { id, stream, data }) = rx.recv().await {
            assert_eq!(id, "job-7");
            let bytes = STANDARD.decode(data).unwrap();
            match stream {
                Stream::Stdout => stdout.extend(bytes),
                Stream::Stderr => stderr.extend(bytes),
            }
        }
        assert_eq!(stdout, "中文 path".as_bytes());
        assert_eq!(stderr, b"err");
    }

    #[tokio::test]
    async fn worker_rejects_an_oversized_request_before_allocating() {
        use tokio::io::AsyncWriteExt;
        let (mut client, mut worker) = tokio::io::duplex(16);
        client.write_u32(u32::MAX).await.unwrap();
        let err = transport::serve(&mut worker).await.unwrap_err();
        assert!(err.to_string().contains("invalid Windows exec frame size"));
    }

    #[test]
    fn quotes_windows_arguments_per_crt_rules() {
        assert_eq!(quote_windows_arg("hello"), "hello");
        assert_eq!(quote_windows_arg(""), "\"\"");
        assert_eq!(quote_windows_arg("a b"), "\"a b\"");
        assert_eq!(quote_windows_arg(r#"say "hi""#), r#""say \"hi\"""#);
        assert_eq!(
            quote_windows_arg(r"C:\Program Files\"),
            r#""C:\Program Files\\""#
        );
        assert_eq!(
            build_windows_command_line("powershell.exe", &["-Command".into(), "echo hi".into()]),
            "powershell.exe -Command \"echo hi\""
        );
    }

    #[test]
    fn merges_utf16_environment_case_insensitively() {
        let base = vec![
            ("Path".to_owned(), r"C:\Windows".to_owned()),
            ("USERPROFILE".to_owned(), r"C:\Users\alice".to_owned()),
        ];
        let mut overrides = BTreeMap::new();
        overrides.insert("PATH".to_owned(), r"C:\Custom".to_owned());
        overrides.insert("FOO".to_owned(), "bar".to_owned());
        let block = merge_utf16_env_block(&base, &overrides);
        assert!(block.ends_with(&[0, 0]));
        let entries: Vec<String> = block[..block.len() - 2]
            .split(|&u| u == 0)
            .map(String::from_utf16_lossy)
            .collect();
        assert_eq!(
            entries,
            vec![
                "FOO=bar".to_owned(),
                r"PATH=C:\Custom".to_owned(),
                r"USERPROFILE=C:\Users\alice".to_owned(),
            ]
        );
    }
}
