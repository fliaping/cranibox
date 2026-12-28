//! Session 0 starts only a copy of the running CraniBox binary. Both the
//! terminal host and the one-shot command worker use the same user and profile.
#[cfg(windows)]
pub use native::*;

/// Quote one argument using Microsoft's `CommandLineToArgvW` / CRT rules.
pub fn quote_windows_arg(arg: &str) -> String {
    if !arg.is_empty()
        && !arg
            .chars()
            .any(|c| matches!(c, ' ' | '\t' | '\n' | '\x0b' | '"'))
    {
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

#[cfg(windows)]
mod native {
    use super::build_windows_command_line;
    use anyhow::{Context, Result, ensure};
    use std::{
        ffi::OsString,
        os::windows::{
            ffi::{OsStrExt, OsStringExt},
            io::{AsRawHandle, FromRawHandle, OwnedHandle},
        },
        path::{Path, PathBuf},
        ptr::{null, null_mut},
    };
    use windows_sys::Win32::{
        Foundation::{CloseHandle, HANDLE},
        System::{
            Environment::{CreateEnvironmentBlock, DestroyEnvironmentBlock},
            Registry::{HKEY_LOCAL_MACHINE, RRF_RT_REG_EXPAND_SZ, RRF_RT_REG_SZ, RegGetValueW},
            RemoteDesktop::{
                WTS_CURRENT_SERVER_HANDLE, WTS_SESSION_INFOW, WTSActive, WTSDisconnected,
                WTSEnumerateSessionsW, WTSFreeMemory, WTSGetActiveConsoleSessionId,
                WTSQueryUserToken,
            },
            Threading::{
                CREATE_BREAKAWAY_FROM_JOB, CREATE_NEW_PROCESS_GROUP, CREATE_NO_WINDOW,
                CREATE_UNICODE_ENVIRONMENT, CreateProcessAsUserW, PROCESS_INFORMATION,
                STARTUPINFOW,
            },
        },
        UI::Shell::GetUserProfileDirectoryW,
    };

    pub struct SignedInUser {
        token: OwnedHandle,
        session: u32,
        home: PathBuf,
    }

    impl SignedInUser {
        fn for_session(session: u32, owner: Option<&Path>) -> Option<Self> {
            if session == 0 || session == u32::MAX {
                return None;
            }
            let mut raw = null_mut();
            // WTSQueryUserToken returns a primary token. Hold this exact token
            // through launch, even if the console switches users in between.
            if unsafe { WTSQueryUserToken(session, &mut raw) } == 0 || raw.is_null() {
                return None;
            }
            let token = unsafe { OwnedHandle::from_raw_handle(raw) };
            let home = profile_dir_for_token(raw)?;
            if let Some(owner) = owner
                && !owner.as_os_str().eq_ignore_ascii_case(home.as_os_str())
            {
                return None;
            }
            Some(Self {
                token,
                session,
                home,
            })
        }

        fn find() -> Option<Self> {
            Self::find_for_owner(read_registry_owner_profile().as_deref())
        }

        fn find_for_owner(owner: Option<&Path>) -> Option<Self> {
            let lookup = |id| Self::for_session(id, owner);
            if let Some(user) = lookup(unsafe { WTSGetActiveConsoleSessionId() }) {
                return Some(user);
            }
            let mut ptr: *mut WTS_SESSION_INFOW = null_mut();
            let mut count = 0;
            if unsafe {
                WTSEnumerateSessionsW(WTS_CURRENT_SERVER_HANDLE, 0, 1, &mut ptr, &mut count)
            } == 0
                || ptr.is_null()
            {
                return None;
            }
            let sessions = unsafe { std::slice::from_raw_parts(ptr, count as usize) };
            let user = [WTSActive, WTSDisconnected].into_iter().find_map(|state| {
                sessions
                    .iter()
                    .filter(|entry| entry.State == state)
                    .find_map(|entry| lookup(entry.SessionId))
            });
            unsafe { WTSFreeMemory(ptr.cast()) };
            user
        }

        pub fn current() -> Result<Self> {
            Self::find().context("Sign in to Windows on the CraniBox desktop before running commands or opening a terminal.")
        }

        #[cfg(not(test))]
        pub(crate) fn start_terminal(&self, state: &Path) -> Result<()> {
            self.launch(&[
                "terminal-host".to_owned(),
                "--state".to_owned(),
                state.to_string_lossy().into_owned(),
                "--home".to_owned(),
                self.home.to_string_lossy().into_owned(),
            ])?;
            Ok(())
        }

        pub fn start_exec(&self, ticket: uuid::Uuid) -> Result<(OwnedHandle, u32)> {
            self.launch(&[
                "--windows-exec-worker".to_owned(),
                ticket.to_string(),
                std::process::id().to_string(),
            ])
        }

        fn launch(&self, args: &[String]) -> Result<(OwnedHandle, u32)> {
            self.launch_on_desktop(args, None)
        }

        fn launch_on_desktop(
            &self,
            args: &[String],
            desktop: Option<&str>,
        ) -> Result<(OwnedHandle, u32)> {
            let exe = std::env::current_exe()?;
            let command = build_windows_command_line(&exe.to_string_lossy(), args);
            let mut command: Vec<u16> = command.encode_utf16().chain([0]).collect();
            let application: Vec<u16> = exe.as_os_str().encode_wide().chain([0]).collect();
            let cwd: Vec<u16> = self.home.as_os_str().encode_wide().chain([0]).collect();
            let token = self.token.as_raw_handle();
            let mut env = null_mut();
            // Never substitute the service environment (which includes local credentials).
            ensure!(
                unsafe { CreateEnvironmentBlock(&mut env, token, 0) } != 0 && !env.is_null(),
                "create Windows user environment: {}",
                std::io::Error::last_os_error()
            );
            let mut startup = STARTUPINFOW {
                cb: size_of::<STARTUPINFOW>() as u32,
                ..Default::default()
            };
            let mut desktop =
                desktop.map(|name| name.encode_utf16().chain([0]).collect::<Vec<_>>());
            if let Some(desktop) = desktop.as_mut() {
                startup.lpDesktop = desktop.as_mut_ptr();
            }
            let mut process = PROCESS_INFORMATION::default();
            // The managed runtime's Job explicitly allows breakaway. Windows forbids
            // both inheriting its handles and joining its Job across sessions.
            let flags = CREATE_NO_WINDOW
                | CREATE_NEW_PROCESS_GROUP
                | CREATE_UNICODE_ENVIRONMENT
                | CREATE_BREAKAWAY_FROM_JOB;
            let ok = unsafe {
                CreateProcessAsUserW(
                    token,
                    application.as_ptr(),
                    command.as_mut_ptr(),
                    null(),
                    null(),
                    0,
                    flags,
                    env,
                    cwd.as_ptr(),
                    &startup,
                    &mut process,
                )
            };
            let error = std::io::Error::last_os_error();
            unsafe { DestroyEnvironmentBlock(env) };
            ensure!(
                ok != 0,
                "start {} in Windows session {}: {error}",
                args[0],
                self.session
            );
            unsafe { CloseHandle(process.hThread) };
            Ok((
                unsafe { OwnedHandle::from_raw_handle(process.hProcess) },
                process.dwProcessId,
            ))
        }
    }

    /// Machine updates run in Session 0. Only the signed-in owner may receive
    /// the new tray. At the login screen HKLM Run will start it on sign-in.
    pub fn restore_owner_tray() -> Result<Option<u32>> {
        let Some(owner) = read_registry_owner_profile() else {
            return Ok(None);
        };
        let Some(user) = SignedInUser::find_for_owner(Some(&owner)) else {
            return Ok(None);
        };
        let (_, pid) =
            user.launch_on_desktop(&["--background".into()], Some(r"winsta0\default"))?;
        Ok(Some(pid))
    }

    pub fn active_user_session() -> Option<u32> {
        SignedInUser::find().map(|user| user.session)
    }

    pub fn owner_profile_dir() -> Option<PathBuf> {
        read_registry_owner_profile().or_else(|| SignedInUser::find().map(|user| user.home))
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
                RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ,
                null_mut(),
                null_mut(),
                &mut bytes,
            )
        };
        if rc != 0 || !(2..=65536).contains(&bytes) {
            return None;
        }
        let mut buf = vec![0u16; (bytes as usize).div_ceil(2)];
        let rc = unsafe {
            RegGetValueW(
                HKEY_LOCAL_MACHINE,
                subkey.as_ptr(),
                value.as_ptr(),
                RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ,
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
}
