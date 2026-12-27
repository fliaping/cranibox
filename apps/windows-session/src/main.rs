//! Windows SCM lifecycle only. No network, desktop, token or identity key access.
//! Task Scheduler owns the interactive user's existing, opt-in recovery task.
#[cfg(any(test, windows))]
fn task(sid: &str) -> Option<String> {
    let tail = sid
        .strip_prefix("S-1-5-21-")
        .or_else(|| sid.strip_prefix("S-1-12-1-"))?;
    let parts: Vec<_> = tail.split('-').collect();
    (parts.len() == 4
        && parts
            .iter()
            .all(|s| s.parse::<u32>().is_ok_and(|n| n.to_string() == *s)))
    .then(|| format!("CraniBox session recovery {sid}"))
}
#[cfg(any(test, windows))]
fn retry_delay(attempt: usize) -> Option<std::time::Duration> {
    [6, 15, 30]
        .get(attempt)
        .map(|&seconds| std::time::Duration::from_secs(seconds))
}
#[cfg(windows)]
mod scm {
    use std::{
        ffi::{OsString, c_void},
        os::windows::{ffi::OsStringExt, process::CommandExt},
        path::PathBuf,
        process::{Command, Stdio},
        ptr::null_mut,
        sync::{
            OnceLock,
            mpsc::{self, SyncSender},
        },
        time::{Duration, Instant},
    };
    use windows_sys::{
        Win32::{
            System::{Services::*, SystemInformation::GetSystemDirectoryW},
            UI::WindowsAndMessaging::*,
        },
        core::w,
    };
    static NOTIFY: OnceLock<SyncSender<()>> = OnceLock::new();
    static STOP: std::sync::atomic::AtomicBool = std::sync::atomic::AtomicBool::new(false);
    use std::sync::atomic::Ordering;
    const NAME: *const u16 = w!("CraniBoxSession");
    unsafe extern "system" fn handler(
        control: u32,
        event: u32,
        _: *mut c_void,
        _: *mut c_void,
    ) -> u32 {
        match control {
            SERVICE_CONTROL_SHUTDOWN | SERVICE_CONTROL_STOP => STOP.store(true, Ordering::Release),
            SERVICE_CONTROL_SESSIONCHANGE
                if matches!(
                    event,
                    WTS_SESSION_LOGON
                        | WTS_SESSION_UNLOCK
                        | WTS_CONSOLE_CONNECT
                        | WTS_REMOTE_CONNECT
                ) => {}
            SERVICE_CONTROL_SESSIONCHANGE | SERVICE_CONTROL_INTERROGATE => return 0,
            _ => return 120,
        }
        if let Some(tx) = NOTIFY.get() {
            let _ = tx.try_send(());
        }
        0
    }
    fn status(handle: SERVICE_STATUS_HANDLE, state: u32, error: u32) {
        let status = SERVICE_STATUS {
            dwServiceType: SERVICE_WIN32_OWN_PROCESS,
            dwCurrentState: state,
            dwControlsAccepted: if state == SERVICE_RUNNING {
                SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN | SERVICE_ACCEPT_SESSIONCHANGE
            } else {
                0
            },
            dwWin32ExitCode: error,
            ..Default::default()
        };
        // SAFETY: the SCM handle is valid until reporting STOPPED.
        unsafe {
            SetServiceStatus(handle, &status);
        }
    }
    fn scheduler() -> Option<PathBuf> {
        let mut buf = [0u16; 32768];
        // SAFETY: the slice has the reported capacity in wide characters.
        let len = unsafe { GetSystemDirectoryW(buf.as_mut_ptr(), buf.len() as u32) } as usize;
        if len == 0 || len >= buf.len() {
            return None;
        }
        Some(PathBuf::from(OsString::from_wide(&buf[..len])).join("schtasks.exe"))
    }
    fn request(program: &std::path::Path, task: &str) -> bool {
        // No shell, no task creation and no caller-supplied executable or arguments.
        let Ok(mut child) = Command::new(program)
            .args(["/Run", "/TN", task])
            .creation_flags(0x08000000)
            .stdin(Stdio::null())
            .stdout(Stdio::null())
            .stderr(Stdio::null())
            .spawn()
        else {
            return false;
        };
        let until = Instant::now() + Duration::from_secs(5);
        while !STOP.load(Ordering::Acquire) && Instant::now() < until {
            match child.try_wait() {
                Ok(Some(status)) => return status.success(),
                Ok(None) => std::thread::sleep(Duration::from_millis(100)),
                Err(_) => break,
            }
        }
        let _ = child.kill();
        let _ = child.wait();
        false
    }
    unsafe extern "system" fn service(_: u32, _: *mut *mut u16) {
        let (tx, rx) = mpsc::sync_channel(1);
        let _ = NOTIFY.set(tx);
        // SAFETY: the name and control handler live for the entire process.
        let handle = unsafe { RegisterServiceCtrlHandlerExW(NAME, Some(handler), null_mut()) };
        if handle.is_null() {
            return;
        }
        let Some((program, task)) =
            scheduler().zip(std::env::args().nth(1).and_then(|v| super::task(&v)))
        else {
            status(handle, SERVICE_STOPPED, 87);
            return;
        };
        status(handle, SERVICE_RUNNING, 0);
        let mut attempt = 0;
        while !STOP.load(Ordering::Acquire) {
            if let Some(delay) = super::retry_delay(attempt) {
                if rx.recv_timeout(delay).is_ok() {
                    attempt = 0;
                    continue;
                }
                if STOP.load(Ordering::Acquire) {
                    break;
                }
                attempt = if request(&program, &task) {
                    3
                } else {
                    attempt + 1
                };
            } else if rx.recv().is_ok() {
                attempt = 0;
            } else {
                break;
            }
        }
        status(handle, SERVICE_STOPPED, 0);
    }
    pub fn run() -> std::io::Result<()> {
        let table = [
            SERVICE_TABLE_ENTRYW {
                lpServiceName: NAME.cast_mut(),
                lpServiceProc: Some(service),
            },
            SERVICE_TABLE_ENTRYW::default(),
        ];
        // SAFETY: terminated service table remains live throughout dispatch.
        if unsafe { StartServiceCtrlDispatcherW(table.as_ptr()) } == 0 {
            return Err(std::io::Error::last_os_error());
        }
        Ok(())
    }
}
#[cfg(windows)]
fn main() -> std::io::Result<()> {
    scm::run()
}
#[cfg(not(windows))]
fn main() {
    eprintln!("Only available under the Windows Service Control Manager");
}
#[cfg(test)]
mod tests {
    #[test]
    fn only_a_fixed_account_task_can_be_requested() {
        assert_eq!(
            super::task("S-1-5-21-1-2-3-1001").unwrap(),
            "CraniBox session recovery S-1-5-21-1-2-3-1001"
        );
        for bad in [
            "S-1-5-18",
            "",
            "S-1-5-21-1-2-3-+4",
            "S-1-5-21-1-2-3-1 /foo",
            "S-1-5-21-1-2-3-4-5",
        ] {
            assert!(super::task(bad).is_none())
        }
    }
    #[test]
    fn failures_do_not_cause_an_endless_restart_loop() {
        assert!(super::retry_delay(2).is_some());
        assert!(super::retry_delay(3).is_none());
    }
}
