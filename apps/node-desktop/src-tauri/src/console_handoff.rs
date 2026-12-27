//! Local tray action only. Never expose a session selector or a peer RPC.
#[derive(Clone, Copy)]
struct Desktop {
    id: u32,
    active_rdp: bool,
    unlocked: bool,
    console_idle: bool,
}

impl Desktop {
    fn eligible(self) -> Option<u32> {
        (self.id != 0
            && self.id != u32::MAX
            && self.active_rdp
            && self.unlocked
            && self.console_idle)
            .then_some(self.id)
    }
}

#[cfg(windows)]
pub use native::{available, configure_recovery, confirm, recovery, setup_driver};

#[cfg(windows)]
mod native {
    use super::Desktop;
    use std::{
        ffi::OsString,
        os::windows::{ffi::OsStringExt, process::CommandExt},
        path::PathBuf,
        process::Command,
        ptr::null_mut,
    };
    use windows_sys::Win32::{
        System::{RemoteDesktop::*, SystemInformation::GetSystemDirectoryW},
        UI::WindowsAndMessaging::*,
    };

    fn query<T>(
        id: u32,
        class: WTS_INFO_CLASS,
        read: impl FnOnce(&[u8]) -> Option<T>,
    ) -> Option<T> {
        let mut data = null_mut();
        let mut bytes = 0;
        // SAFETY: WTS allocates the buffer and returns its byte length. Read it
        // only for the duration of this call, and release even on parse failure.
        unsafe {
            if WTSQuerySessionInformationW(
                WTS_CURRENT_SERVER_HANDLE,
                id,
                class,
                &mut data,
                &mut bytes,
            ) == 0
                || data.is_null()
            {
                return None;
            }
            let result = read(std::slice::from_raw_parts(data.cast(), bytes as usize));
            WTSFreeMemory(data.cast());
            result
        }
    }

    fn candidate() -> Option<u32> {
        let session = query(WTS_CURRENT_SESSION, WTSSessionInfoEx, |bytes| {
            if bytes.len() < size_of::<WTSINFOEXW>() {
                return None;
            }
            // SAFETY: the requested class returns WTSINFOEXW. Only level 1
            // defines the union member accessed here.
            let info = unsafe { bytes.as_ptr().cast::<WTSINFOEXW>().read_unaligned() };
            if info.Level != 1 {
                return None;
            }
            Some(unsafe { info.Data.WTSInfoExLevel1 })
        })?;
        let protocol = query(WTS_CURRENT_SESSION, WTSClientProtocolType, |b| {
            Some(u16::from_ne_bytes(b.try_into().ok()?))
        })?;
        // SAFETY: no input pointers. The sentinel denotes a console transition.
        let console = unsafe { WTSGetActiveConsoleSessionId() };
        if console == u32::MAX || console == session.SessionId {
            return None;
        }
        let state = query(console, WTSConnectState, |b| {
            Some(i32::from_ne_bytes(b.try_into().ok()?))
        })?;
        let vacant = query(console, WTSUserName, |b| Some(b.starts_with(&[0, 0])))?;
        Desktop {
            id: session.SessionId,
            active_rdp: session.SessionState == WTSActive && protocol == 2,
            unlocked: session.SessionFlags == WTS_SESSIONSTATE_UNLOCK as i32,
            console_idle: state == WTSConnected && vacant,
        }
        .eligible()
    }

    pub fn available() -> bool {
        candidate().is_some()
    }

    fn dialog(message: &str, style: MESSAGEBOX_STYLE) -> i32 {
        let text: Vec<u16> = message.encode_utf16().chain([0]).collect();
        // SAFETY: the message and title are terminated and live through the call.
        unsafe {
            MessageBoxW(
                null_mut(),
                text.as_ptr(),
                windows_sys::w!("CraniBox"),
                style | MB_SETFOREGROUND,
            )
        }
    }

    // Task Scheduler owns the lifetime of the user process. No service account
    // executes a user-writable desktop binary or handles its network traffic.
    pub fn recovery(action: &str) -> anyhow::Result<bool> {
        let mut buf = [0u16; 32768];
        // SAFETY: the buffer is writable for the declared length.
        let n = unsafe { GetSystemDirectoryW(buf.as_mut_ptr(), buf.len() as u32) } as usize;
        anyhow::ensure!(n > 0 && n < buf.len(), "Cannot locate System32");
        let dir = PathBuf::from(OsString::from_wide(&buf[..n]));
        let output = Command::new(dir.join(r"WindowsPowerShell\v1.0\powershell.exe"))
            .args([
                "-NoProfile",
                "-NonInteractive",
                "-Command",
                include_str!("../windows/recovery.ps1"),
            ])
            .env("CRANIBOX_APP_EXE", std::env::current_exe()?)
            .env("CRANIBOX_RECOVERY", action)
            .creation_flags(0x08000000)
            .output()?;
        anyhow::ensure!(
            output.status.success(),
            "{}",
            String::from_utf8_lossy(&output.stderr)
                .chars()
                .take(400)
                .collect::<String>()
        );
        Ok(String::from_utf8_lossy(&output.stdout).trim() == "enabled")
    }

    pub fn configure_recovery(set_startup: impl FnOnce(bool) -> anyhow::Result<()>) {
        let locale = cranibox_node_desktop::i18n::resolve(
            &cranibox_node::peer::config::path_for(&cranibox_node::settings::default_path()),
        );
        let run = || -> anyhow::Result<()> {
            let enabled = recovery("status")?;
            let message = if enabled {
                locale.text(
                    "关闭登录后自动恢复？这将删除当前用户的 CraniBox 计划任务，切回普通登录启动。",
                    "Return to normal start at login and remove this user’s CraniBox recovery task?",
                )
            } else {
                locale.text(
                    "启用登录后自动恢复？Windows 任务计划程序将在登录、解锁、重新连接远程会话或返回控制台后启动 CraniBox，异常退出后最多重试三次。需要先登录 Windows。",
                    "Enable recovery at sign-in, unlock and session reconnection? Windows Task Scheduler will retry up to three times after a crash. Windows sign-in is required.",
                )
            };
            if dialog(message, MB_YESNO | MB_DEFBUTTON2 | MB_ICONQUESTION) == IDYES {
                recovery(if enabled { "remove" } else { "enable" })?;
                anyhow::ensure!(
                    recovery("status")? != enabled,
                    "Windows did not apply the change"
                );
                set_startup(!enabled)?;
                dialog(
                    if enabled {
                        locale.text("自动恢复已关闭。", "Recovery disabled.")
                    } else {
                        locale.text(
                            "自动恢复已开启，下次登录生效。",
                            "Recovery enabled at next sign-in.",
                        )
                    },
                    MB_ICONINFORMATION,
                );
            }
            Ok(())
        };
        if let Err(error) = run() {
            let title = locale.text("Windows 任务计划程序", "Task Scheduler");
            dialog(&format!("{title}\n\n{error}"), MB_ICONERROR);
        }
    }

    fn handoff(id: u32) -> bool {
        let mut buf = [0u16; 32768];
        // SAFETY: the buffer is writable and its capacity is given in WCHARs.
        let n = unsafe { GetSystemDirectoryW(buf.as_mut_ptr(), buf.len() as u32) } as usize;
        if n == 0 || n >= buf.len() || candidate() != Some(id) {
            return false;
        }
        let dir = PathBuf::from(OsString::from_wide(&buf[..n]));
        Command::new(dir.join("tscon.exe"))
            .args([&id.to_string(), "/dest:console"])
            .creation_flags(0x08000000) // CREATE_NO_WINDOW
            .status()
            .is_ok_and(|s| s.success())
    }

    pub fn setup_driver() {
        use std::sync::Mutex;
        static SETUP: Mutex<()> = Mutex::new(());
        let Ok(_guard) = SETUP.try_lock() else {
            return;
        };
        let locale = cranibox_node_desktop::i18n::resolve(
            &cranibox_node::peer::config::path_for(&cranibox_node::settings::default_path()),
        );
        if dialog(
            locale.text(
                "安装内置虚拟显示驱动 MttVDD 26.12.3？Windows 将请求管理员确认。安装后可在远程桌面的显示器菜单中添加虚拟屏。",
                "Install the verified MttVDD 26.12.3 driver? Windows may ask for administrator approval. Afterward you can add virtual displays in the remote desktop menu.",
            ),
            MB_YESNO | MB_DEFBUTTON2 | MB_ICONWARNING,
        ) != IDYES
        {
            return;
        }
        match cranibox_node::desktop_service::tailremote::setup_display_driver(false) {
            Ok(0) => {
                dialog(
                    locale.text(
                        "虚拟显示驱动已就绪。请重新打开显示器菜单。",
                        "Driver ready. Reopen the display menu.",
                    ),
                    MB_ICONINFORMATION,
                );
            }
            Ok(1) => {}
            Ok(2) => {
                dialog(
                    locale.text(
                        "请在设备管理器中启用 MttVDD。",
                        "Enable MttVDD in Device Manager.",
                    ),
                    MB_ICONWARNING,
                );
            }
            result => {
                let reason = match result {
                    Err(err) => err.to_string(),
                    Ok(code) => format!("Installer exit code {code}"),
                };
                let heading = locale.text("虚拟显示驱动安装失败", "MttVDD installation failed");
                dialog(&format!("{heading}\n\n{reason}"), MB_ICONERROR);
            }
        }
    }

    pub fn confirm() {
        let Some(id) = candidate() else {
            return;
        };
        let locale = cranibox_node_desktop::i18n::resolve(
            &cranibox_node::peer::config::path_for(&cranibox_node::settings::default_path()),
        );
        if dialog(
            locale.text(
                "断开当前 RDP 连接并将桌面移到控制台？\n\n可以继续使用 CraniBox。能访问这台电脑或虚拟机控制台的人也能看到和操作已解锁的桌面。Windows 原有锁屏策略仍生效。",
                "Disconnect RDP and leave this desktop unlocked on the console?\n\nCraniBox stays connected. Anyone with console access can see and control it until Windows locks.",
            ),
            MB_YESNO | MB_DEFBUTTON2 | MB_ICONWARNING,
        ) == IDYES
            && !handoff(id)
        {
            dialog(
                locale.text(
                    "Windows 未能切换桌面。请检查控制台是否空闲，以及当前账户是否有权限。也可以直接从虚拟机控制台登录。",
                    "Windows could not transfer this session. Check permissions and console availability, or sign in at the console.",
                ),
                MB_ICONERROR,
            );
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn only_an_unlocked_active_rdp_session_can_move_to_an_empty_console() {
        let ready = Desktop {
            id: 7,
            active_rdp: true,
            unlocked: true,
            console_idle: true,
        };
        assert_eq!(ready.eligible(), Some(7));
        for denied in [
            Desktop { id: 0, ..ready },
            Desktop {
                id: u32::MAX,
                ..ready
            },
            Desktop {
                unlocked: false,
                ..ready
            },
            Desktop {
                active_rdp: false,
                ..ready
            },
            Desktop {
                console_idle: false,
                ..ready
            },
        ] {
            assert_eq!(denied.eligible(), None);
        }
    }
}
