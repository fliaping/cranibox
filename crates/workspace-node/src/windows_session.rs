//! Windows Session 0 service helpers: run interactive-user commands (`exec`) under
//! the signed-in user's token rather than `NT AUTHORITY\SYSTEM`, and locate the
//! owner's profile directory when the node runs as a machine service.
use std::collections::BTreeMap;

/// Quote one argument using Microsoft's `CommandLineToArgvW` / CRT rules.
pub fn quote_windows_arg(arg: &str) -> String {
    if !arg.is_empty() && !arg.chars().any(|c| matches!(c, ' ' | '\t' | '\n' | '\x0b' | '"')) {
        return arg.to_owned();
    }
    let mut out = String::with_capacity(arg.len() + 2);
    out.push('"');
    let mut backslashes = 0usize;
    for ch in arg.chars() {
        match ch {
            '\\' => backslashes += 1,
            '"' => {
                for _ in 0..(backslashes * 2 + 1) {
                    out.push('\\');
                }
                out.push('"');
                backslashes = 0;
            }
            _ => {
                for _ in 0..backslashes {
                    out.push('\\');
                }
                backslashes = 0;
                out.push(ch);
            }
        }
    }
    for _ in 0..(backslashes * 2) {
        out.push('\\');
    }
    out.push('"');
    out
}

pub fn build_windows_command_line(program: &str, args: &[String]) -> String {
    let mut line = quote_windows_arg(program);
    for arg in args {
        line.push(' ');
        line.push_str(&quote_windows_arg(arg));
    }
    line
}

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
pub use native::{active_user_session, execute_as_user, is_service_session, owner_profile_dir};

#[cfg(windows)]
mod native {
    use super::{build_windows_command_line, merge_utf16_env_block};
    use agent_workspace_runtime::protocol::{ExecRequest, MAX_OUTPUT, Outcome, Stream, Wire};
    use anyhow::{Context, Result, anyhow, bail, ensure};
    use base64::{Engine as _, engine::general_purpose::STANDARD};
    use std::{
        collections::BTreeMap,
        ffi::OsString,
        fs::File,
        io::Read,
        os::windows::{ffi::OsStringExt, io::FromRawHandle},
        path::{Path, PathBuf},
        ptr::{null, null_mut},
        sync::{
            Arc,
            atomic::{AtomicUsize, Ordering},
        },
        time::Duration,
    };
    use tokio::sync::mpsc;
    use tokio_util::sync::CancellationToken;
    use windows_sys::Win32::{
        Foundation::{
            CloseHandle, GetLastError, HANDLE, HANDLE_FLAG_INHERIT, INVALID_HANDLE_VALUE,
            SetHandleInformation, WAIT_OBJECT_0,
        },
        Security::{
            DuplicateTokenEx, SECURITY_ATTRIBUTES, SecurityImpersonation, TOKEN_ALL_ACCESS,
            TOKEN_ASSIGN_PRIMARY, TOKEN_DUPLICATE, TOKEN_QUERY, TokenPrimary,
        },
        Storage::FileSystem::{
            CreateFileW, FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ, FILE_SHARE_WRITE, OPEN_EXISTING,
        },
        System::{
            Environment::{CreateEnvironmentBlock, DestroyEnvironmentBlock},
            JobObjects::{
                AssignProcessToJobObject, CreateJobObjectW, JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE,
                JOBOBJECT_EXTENDED_LIMIT_INFORMATION, JobObjectExtendedLimitInformation,
                SetInformationJobObject, TerminateJobObject,
            },
            Pipes::CreatePipe,
            Registry::{HKEY_LOCAL_MACHINE, RRF_RT_REG_SZ, RegGetValueW},
            RemoteDesktop::{
                ProcessIdToSessionId, WTS_CURRENT_SERVER_HANDLE, WTS_SESSION_INFOW, WTSActive,
                WTSDisconnected, WTSEnumerateSessionsW, WTSFreeMemory,
                WTSGetActiveConsoleSessionId, WTSQueryUserToken,
            },
            Threading::{
                CREATE_NO_WINDOW, CREATE_SUSPENDED, CREATE_UNICODE_ENVIRONMENT,
                CreateProcessAsUserW, GetCurrentProcessId, GetExitCodeProcess,
                PROCESS_INFORMATION, ResumeThread, STARTF_USESTDHANDLES, STARTUPINFOW,
                WaitForSingleObject,
            },
        },
        UI::Shell::GetUserProfileDirectoryW,
    };

    const MAX_CHUNK: usize = 32 * 1024;
    const GENERIC_READ_ACCESS: u32 = 0x8000_0000;

    struct OwnedHandle(HANDLE);
    impl OwnedHandle {
        fn new(h: HANDLE) -> Option<Self> {
            (!h.is_null() && h != INVALID_HANDLE_VALUE).then_some(Self(h))
        }
        fn raw(&self) -> HANDLE {
            self.0
        }
        fn into_raw(self) -> HANDLE {
            let h = self.0;
            std::mem::forget(self);
            h
        }
    }
    impl Drop for OwnedHandle {
        fn drop(&mut self) {
            if !self.0.is_null() && self.0 != INVALID_HANDLE_VALUE {
                unsafe {
                    CloseHandle(self.0);
                }
            }
        }
    }
    unsafe impl Send for OwnedHandle {}
    unsafe impl Sync for OwnedHandle {}

    struct JobGuard(HANDLE);
    impl JobGuard {
        fn kill(&self) {
            unsafe {
                TerminateJobObject(self.0, 1);
            }
        }
    }
    impl Drop for JobGuard {
        fn drop(&mut self) {
            self.kill();
            unsafe {
                CloseHandle(self.0);
            }
        }
    }
    unsafe impl Send for JobGuard {}
    unsafe impl Sync for JobGuard {}

    pub fn is_service_session() -> bool {
        if std::env::var_os(cranibox_desktop::WINDOWS_SERVICE_ENV).is_some() {
            return true;
        }
        let mut session_id = u32::MAX;
        unsafe {
            ProcessIdToSessionId(GetCurrentProcessId(), &mut session_id) != 0 && session_id == 0
        }
    }

    fn query_primary_user_token(session_id: u32) -> Option<OwnedHandle> {
        if session_id == 0 || session_id == u32::MAX {
            return None;
        }
        let mut raw_token: HANDLE = null_mut();
        if unsafe { WTSQueryUserToken(session_id, &mut raw_token) } == 0 {
            return None;
        }
        let token = OwnedHandle::new(raw_token)?;
        let mut primary: HANDLE = null_mut();
        let ok = unsafe {
            DuplicateTokenEx(
                token.raw(),
                TOKEN_ALL_ACCESS | TOKEN_ASSIGN_PRIMARY | TOKEN_DUPLICATE | TOKEN_QUERY,
                null(),
                SecurityImpersonation,
                TokenPrimary,
                &mut primary,
            )
        };
        if ok == 0 {
            return None;
        }
        OwnedHandle::new(primary)
    }

    /// Find a signed-in interactive Windows user session (preferring the active console
    /// session, then any active session, then any remaining logged-in user session).
    pub fn active_user_session() -> Option<u32> {
        let console = unsafe { WTSGetActiveConsoleSessionId() };
        if query_primary_user_token(console).is_some() {
            return Some(console);
        }
        let mut ptr: *mut WTS_SESSION_INFOW = null_mut();
        let mut count: u32 = 0;
        if unsafe { WTSEnumerateSessionsW(WTS_CURRENT_SERVER_HANDLE, 0, 1, &mut ptr, &mut count) }
            == 0
            || ptr.is_null()
        {
            return None;
        }
        let sessions = unsafe { std::slice::from_raw_parts(ptr, count as usize) };
        let mut active_candidate = None;
        let mut disconnected_candidate = None;
        for info in sessions {
            if info.SessionId == 0 || info.SessionId == u32::MAX {
                continue;
            }
            if info.State == WTSActive && active_candidate.is_none() {
                if query_primary_user_token(info.SessionId).is_some() {
                    active_candidate = Some(info.SessionId);
                }
            } else if info.State == WTSDisconnected && disconnected_candidate.is_none() {
                if query_primary_user_token(info.SessionId).is_some() {
                    disconnected_candidate = Some(info.SessionId);
                }
            }
        }
        unsafe {
            WTSFreeMemory(ptr.cast());
        }
        active_candidate.or(disconnected_candidate)
    }

    fn profile_dir_for_token(token: HANDLE) -> Option<PathBuf> {
        let mut len: u32 = 0;
        unsafe {
            GetUserProfileDirectoryW(token, null_mut(), &mut len);
        }
        if len == 0 || len > 32768 {
            return None;
        }
        let mut buf = vec![0u16; len as usize];
        if unsafe { GetUserProfileDirectoryW(token, buf.as_mut_ptr(), &mut len) } == 0 {
            return None;
        }
        let end = buf.iter().position(|&c| c == 0).unwrap_or(buf.len());
        (end > 0).then(|| PathBuf::from(OsString::from_wide(&buf[..end])))
    }

    fn read_registry_owner_profile() -> Option<PathBuf> {
        let subkey: Vec<u16> = "SOFTWARE\\CraniBox\0".encode_utf16().collect();
        let value: Vec<u16> = "OwnerProfile\0".encode_utf16().collect();
        let mut bytes: u32 = 0;
        let rc = unsafe {
            RegGetValueW(
                HKEY_LOCAL_MACHINE,
                subkey.as_ptr(),
                value.as_ptr(),
                RRF_RT_REG_SZ,
                null_mut(),
                null_mut(),
                &mut bytes,
            )
        };
        if rc != 0 || bytes < 2 || bytes > 65536 {
            return None;
        }
        let mut buf = vec![0u16; (bytes as usize + 1) / 2];
        let rc = unsafe {
            RegGetValueW(
                HKEY_LOCAL_MACHINE,
                subkey.as_ptr(),
                value.as_ptr(),
                RRF_RT_REG_SZ,
                null_mut(),
                buf.as_mut_ptr().cast(),
                &mut bytes,
            )
        };
        if rc != 0 {
            return None;
        }
        let end = buf.iter().position(|&c| c == 0).unwrap_or(buf.len());
        (end > 0).then(|| PathBuf::from(OsString::from_wide(&buf[..end])))
    }

    pub fn owner_profile_dir() -> Option<PathBuf> {
        if let Some(session) = active_user_session()
            && let Some(token) = query_primary_user_token(session)
            && let Some(dir) = profile_dir_for_token(token.raw())
        {
            return Some(dir);
        }
        read_registry_owner_profile()
    }

    fn read_user_env_entries(token: HANDLE) -> Vec<(String, String)> {
        let mut block: *mut core::ffi::c_void = null_mut();
        if unsafe { CreateEnvironmentBlock(&mut block, token, 0) } == 0 || block.is_null() {
            return Vec::new();
        }
        let mut entries = Vec::new();
        let mut ptr = block as *const u16;
        unsafe {
            while *ptr != 0 {
                let mut len = 0usize;
                while *ptr.add(len) != 0 {
                    len += 1;
                }
                let slice = std::slice::from_raw_parts(ptr, len);
                let s = String::from_utf16_lossy(slice);
                if let Some((k, v)) = s.split_once('=')
                    && !k.is_empty()
                {
                    entries.push((k.to_owned(), v.to_owned()));
                }
                ptr = ptr.add(len + 1);
            }
            DestroyEnvironmentBlock(block);
        }
        entries
    }

    /// Resolve a bare program name against the target user's PATH + PATHEXT so tools
    /// installed in the user profile (`cargo`, `npm`, `claude`, etc.) are found even
    /// when invoked from Session 0.
    fn resolve_program_in_user_path(program: &str, env: &[(String, String)]) -> String {
        if program.contains(['\\', '/', ':']) {
            return program.to_owned();
        }
        let path_val = env
            .iter()
            .find(|(k, _)| k.eq_ignore_ascii_case("PATH"))
            .map(|(_, v)| v.as_str())
            .unwrap_or_default();
        if path_val.is_empty() {
            return program.to_owned();
        }
        let has_ext = Path::new(program).extension().is_some();
        let exts: Vec<String> = if has_ext {
            vec![String::new()]
        } else {
            let pathext = env
                .iter()
                .find(|(k, _)| k.eq_ignore_ascii_case("PATHEXT"))
                .map(|(_, v)| v.as_str())
                .unwrap_or(".COM;.EXE;.BAT;.CMD");
            pathext
                .split(';')
                .filter(|s| !s.is_empty())
                .map(str::to_owned)
                .collect()
        };
        for dir in std::env::split_paths(path_val) {
            for ext in &exts {
                let candidate = dir.join(format!("{program}{ext}"));
                if candidate.is_file() {
                    return candidate.to_string_lossy().into_owned();
                }
            }
        }
        program.to_owned()
    }

    fn create_inheritable_pipe() -> Result<(OwnedHandle, OwnedHandle)> {
        let sa = SECURITY_ATTRIBUTES {
            nLength: size_of::<SECURITY_ATTRIBUTES>() as u32,
            lpSecurityDescriptor: null_mut(),
            bInheritHandle: 1,
        };
        let mut read_h: HANDLE = null_mut();
        let mut write_h: HANDLE = null_mut();
        ensure!(
            unsafe { CreatePipe(&mut read_h, &mut write_h, &sa, 0) } != 0,
            "create pipe: {}",
            std::io::Error::last_os_error()
        );
        let read = OwnedHandle::new(read_h).context("invalid pipe read handle")?;
        let write = OwnedHandle::new(write_h).context("invalid pipe write handle")?;
        // Parent read end must NOT be inherited by child.
        ensure!(
            unsafe { SetHandleInformation(read.raw(), HANDLE_FLAG_INHERIT, 0) } != 0,
            "clear pipe read inherit flag: {}",
            std::io::Error::last_os_error()
        );
        Ok((read, write))
    }

    fn open_nul_stdin() -> Result<OwnedHandle> {
        let sa = SECURITY_ATTRIBUTES {
            nLength: size_of::<SECURITY_ATTRIBUTES>() as u32,
            lpSecurityDescriptor: null_mut(),
            bInheritHandle: 1,
        };
        let path: Vec<u16> = "NUL\0".encode_utf16().collect();
        let h = unsafe {
            CreateFileW(
                path.as_ptr(),
                GENERIC_READ_ACCESS,
                FILE_SHARE_READ | FILE_SHARE_WRITE,
                &sa,
                OPEN_EXISTING,
                FILE_ATTRIBUTE_NORMAL,
                null_mut(),
            )
        };
        OwnedHandle::new(h).ok_or_else(|| anyhow!("open NUL stdin: {}", std::io::Error::last_os_error()))
    }

    fn spawn_pipe_reader(
        read_handle: OwnedHandle,
        id: String,
        stream: Stream,
        tx: mpsc::Sender<Wire>,
        budget: Arc<AtomicUsize>,
    ) -> tokio::task::JoinHandle<Result<()>> {
        tokio::task::spawn_blocking(move || {
            let mut file = unsafe { File::from_raw_handle(read_handle.into_raw().cast()) };
            let mut buf = [0u8; MAX_CHUNK];
            loop {
                let n = file.read(&mut buf)?;
                if n == 0 {
                    return Ok(());
                }
                let mut prior = budget.load(Ordering::Relaxed);
                loop {
                    match budget.compare_exchange_weak(
                        prior,
                        prior.saturating_sub(n),
                        Ordering::Relaxed,
                        Ordering::Relaxed,
                    ) {
                        Ok(_) => break,
                        Err(left) => prior = left,
                    }
                }
                let send = n.min(prior);
                if send == 0 {
                    continue;
                }
                let output = Wire::Output {
                    id: id.clone(),
                    stream,
                    data: STANDARD.encode(&buf[..send]),
                };
                if tx.blocking_send(output).is_err() {
                    return Ok(());
                }
            }
        })
    }

    struct SpawnedUserProcess {
        proc_h: OwnedHandle,
        job: JobGuard,
        stdout_read: OwnedHandle,
        stderr_read: OwnedHandle,
    }

    fn spawn_user_process(request: &ExecRequest) -> Result<SpawnedUserProcess> {
        let Some(session_id) = active_user_session() else {
            bail!("No Windows user is currently signed in. Sign in via Remote Desktop first.");
        };
        let token = query_primary_user_token(session_id)
            .context("Failed to obtain signed-in Windows user token")?;
        let base_env = read_user_env_entries(token.raw());
        let resolved = resolve_program_in_user_path(&request.program, &base_env);
        let lower = resolved.to_ascii_lowercase();
        let cmdline = if lower.ends_with(".cmd") || lower.ends_with(".bat") {
            let mut args = vec!["/c".to_owned(), resolved];
            args.extend(request.args.clone());
            build_windows_command_line("cmd.exe", &args)
        } else {
            build_windows_command_line(&resolved, &request.args)
        };
        let mut cmd_wide: Vec<u16> = cmdline.encode_utf16().chain([0]).collect();

        let overrides: BTreeMap<String, String> = request
            .env
            .iter()
            .map(|(k, v)| (k.clone(), v.clone()))
            .collect();
        let env_block = merge_utf16_env_block(&base_env, &overrides);

        let cwd_path = request
            .cwd
            .as_deref()
            .filter(|s| !s.is_empty())
            .map(PathBuf::from)
            .or_else(|| profile_dir_for_token(token.raw()));
        let cwd_wide: Option<Vec<u16>> = cwd_path
            .as_ref()
            .map(|p| p.to_string_lossy().encode_utf16().chain([0]).collect());

        let stdin_h = open_nul_stdin()?;
        let (stdout_read, stdout_write) = create_inheritable_pipe()?;
        let (stderr_read, stderr_write) = create_inheritable_pipe()?;

        let mut si: STARTUPINFOW = unsafe { std::mem::zeroed() };
        si.cb = size_of::<STARTUPINFOW>() as u32;
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdInput = stdin_h.raw();
        si.hStdOutput = stdout_write.raw();
        si.hStdError = stderr_write.raw();

        let mut pi: PROCESS_INFORMATION = unsafe { std::mem::zeroed() };
        let ok = unsafe {
            CreateProcessAsUserW(
                token.raw(),
                null(),
                cmd_wide.as_mut_ptr(),
                null(),
                null(),
                1,
                CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT | CREATE_SUSPENDED,
                env_block.as_ptr().cast(),
                cwd_wide.as_ref().map_or(null(), |v| v.as_ptr()),
                &si,
                &mut pi,
            )
        };
        if ok == 0 {
            let err = unsafe { GetLastError() };
            bail!("start command as signed-in user failed (Win32 error {err})");
        }
        let proc_h = OwnedHandle::new(pi.hProcess).context("missing child process handle")?;
        let thread_h = OwnedHandle::new(pi.hThread).context("missing child thread handle")?;
        // Close parent copies of child's write ends immediately so EOF is observed on exit.
        drop(stdin_h);
        drop(stdout_write);
        drop(stderr_write);

        let job = unsafe {
            let j = CreateJobObjectW(null(), null());
            ensure!(!j.is_null(), "create Windows Job Object");
            let guard = JobGuard(j);
            let mut info: JOBOBJECT_EXTENDED_LIMIT_INFORMATION = std::mem::zeroed();
            info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
            ensure!(
                SetInformationJobObject(
                    j,
                    JobObjectExtendedLimitInformation,
                    (&info as *const JOBOBJECT_EXTENDED_LIMIT_INFORMATION).cast(),
                    size_of::<JOBOBJECT_EXTENDED_LIMIT_INFORMATION>() as u32,
                ) != 0,
                "configure Windows Job Object"
            );
            ensure!(
                AssignProcessToJobObject(j, proc_h.raw()) != 0,
                "assign child to Windows Job Object"
            );
            ensure!(
                ResumeThread(thread_h.raw()) != u32::MAX,
                "resume child process primary thread"
            );
            guard
        };
        drop(thread_h);
        Ok(SpawnedUserProcess {
            proc_h,
            job,
            stdout_read,
            stderr_read,
        })
    }

    pub async fn execute_as_user(
        id: &str,
        request: ExecRequest,
        cancel: CancellationToken,
        tx: mpsc::Sender<Wire>,
    ) -> Result<(Option<i32>, Outcome)> {
        let SpawnedUserProcess {
            proc_h,
            job,
            stdout_read,
            stderr_read,
        } = spawn_user_process(&request)?;

        let budget = Arc::new(AtomicUsize::new(MAX_OUTPUT + 1));
        let mut out_task = spawn_pipe_reader(
            stdout_read,
            id.to_owned(),
            Stream::Stdout,
            tx.clone(),
            budget.clone(),
        );
        let mut err_task = spawn_pipe_reader(
            stderr_read,
            id.to_owned(),
            Stream::Stderr,
            tx,
            budget,
        );

        let wait_raw = proc_h.raw() as usize;
        let wait_proc = tokio::task::spawn_blocking(move || -> Option<i32> {
            let handle = wait_raw as HANDLE;
            let waited = unsafe { WaitForSingleObject(handle, u32::MAX) };
            if waited != WAIT_OBJECT_0 {
                return None;
            }
            let mut code: u32 = 0;
            if unsafe { GetExitCodeProcess(handle, &mut code) } != 0 {
                Some(code as i32)
            } else {
                None
            }
        });

        let outcome = tokio::select! {
            res = wait_proc => (res.ok().flatten(), Outcome::Exited),
            _ = cancel.cancelled() => (None, Outcome::Cancelled),
            _ = tokio::time::sleep(Duration::from_secs(request.timeout_secs)) => (None, Outcome::TimedOut),
        };
        job.kill();
        drop(job);
        let _ = tokio::time::timeout(Duration::from_secs(2), async {
            let _ = (&mut out_task).await;
            let _ = (&mut err_task).await;
        })
        .await;
        drop(proc_h);
        Ok(outcome)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn quotes_windows_arguments_per_crt_rules() {
        assert_eq!(quote_windows_arg("hello"), "hello");
        assert_eq!(quote_windows_arg(""), "\"\"");
        assert_eq!(quote_windows_arg("a b"), "\"a b\"");
        assert_eq!(quote_windows_arg(r#"say "hi""#), r#""say \"hi\"""#);
        assert_eq!(quote_windows_arg(r"C:\Program Files\"), r#""C:\Program Files\\""#);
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
