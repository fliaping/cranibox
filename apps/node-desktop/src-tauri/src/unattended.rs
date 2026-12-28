//! Cross-platform unattended reboot readiness checks and system-settings guides.
//!
//! Strictly read-only inspection: never reads, stores, or transmits OS login
//! credentials (such as Windows `DefaultPassword`/LSA secrets or macOS `kcpassword`).
//! System changes are left to native OS settings and official tools.
use anyhow::{Context, Result, bail, ensure};
use serde::Serialize;
use std::path::Path;

#[cfg(any(target_os = "macos", target_os = "linux", target_os = "windows"))]
use std::time::Duration;

#[derive(Debug, Clone, Copy, Serialize, PartialEq, Eq)]
#[serde(rename_all = "snake_case")]
pub enum CheckState {
    Ready,
    ActionNeeded,
    Blocked,
    Unknown,
}

#[derive(Debug, Clone, Serialize, PartialEq, Eq)]
pub struct AutostartCheck {
    pub state: CheckState,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub recovery_task: Option<bool>,
}

#[derive(Debug, Clone, Serialize, PartialEq, Eq)]
pub struct AutologinCheck {
    pub state: CheckState,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub user: Option<String>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub current_user: Option<String>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub blocker: Option<String>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub manager: Option<String>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub session: Option<String>,
}

#[derive(Debug, Clone, Serialize, PartialEq, Eq)]
pub struct SleepCheck {
    pub state: CheckState,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub minutes: Option<u32>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub autorestart_after_power_loss: Option<bool>,
}

#[derive(Debug, Clone, Default, Serialize, PartialEq, Eq)]
pub struct GuideCommands {
    #[serde(skip_serializing_if = "Option::is_none")]
    pub autologin: Option<String>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub sleep: Option<String>,
}

#[derive(Debug, Clone, Serialize, PartialEq, Eq)]
pub struct UnattendedStatus {
    pub platform: &'static str,
    pub ready: bool,
    pub autostart: AutostartCheck,
    pub autologin: AutologinCheck,
    pub sleep: SleepCheck,
    pub actions: Vec<&'static str>,
    pub commands: GuideCommands,
}

pub const AUTOLOGON_URL: &str = "https://learn.microsoft.com/sysinternals/downloads/autologon";

fn overall_ready(autostart: CheckState, autologin: CheckState, sleep: CheckState) -> bool {
    autostart == CheckState::Ready
        && autologin == CheckState::Ready
        && matches!(sleep, CheckState::Ready | CheckState::Unknown)
}

/// Inspect the current OS's unattended reboot readiness without modifying system state.
pub async fn inspect(autostart_on: bool, recovery_task: Option<bool>) -> UnattendedStatus {
    let autostart = AutostartCheck {
        state: if autostart_on {
            CheckState::Ready
        } else {
            CheckState::ActionNeeded
        },
        recovery_task,
    };

    #[cfg(target_os = "macos")]
    {
        inspect_macos(autostart).await
    }
    #[cfg(target_os = "windows")]
    {
        inspect_windows(autostart).await
    }
    #[cfg(target_os = "linux")]
    {
        inspect_linux(autostart).await
    }
    #[cfg(not(any(target_os = "macos", target_os = "windows", target_os = "linux")))]
    {
        let autologin = AutologinCheck {
            state: CheckState::Unknown,
            user: None,
            current_user: None,
            blocker: None,
            manager: None,
            session: None,
        };
        let sleep = SleepCheck {
            state: CheckState::Unknown,
            minutes: None,
            autorestart_after_power_loss: None,
        };
        UnattendedStatus {
            platform: std::env::consts::OS,
            ready: overall_ready(autostart.state, autologin.state, sleep.state),
            autostart,
            autologin,
            sleep,
            actions: Vec::new(),
            commands: GuideCommands::default(),
        }
    }
}

/// Open a fixed, allowlisted native settings screen or official download link.
/// Windows tray action (`configure_recovery`) is handled directly in `main.rs`
/// where Tauri handles live.
pub async fn run_system_action(action: &str) -> Result<()> {
    #[cfg(target_os = "macos")]
    {
        match action {
            "open_autologin_settings" => {
                open_macos_url(&[
                    "x-apple.systempreferences:com.apple.Users-Groups-Settings.extension",
                    "x-apple.systempreferences:com.apple.preferences.users",
                ])
                .await
            }
            "open_filevault_settings" => {
                open_macos_url(&[
                    "x-apple.systempreferences:com.apple.settings.PrivacySecurity.extension?Privacy_FileVault",
                    "x-apple.systempreferences:com.apple.preference.security?FDE",
                ])
                .await
            }
            "open_sleep_settings" => {
                open_macos_url(&[
                    "x-apple.systempreferences:com.apple.Battery-Settings.extension",
                    "x-apple.systempreferences:com.apple.Lock-Screen-Settings.extension",
                ])
                .await
            }
            "open_lock_settings" => {
                open_macos_url(&[
                    "x-apple.systempreferences:com.apple.Lock-Screen-Settings.extension",
                ])
                .await
            }
            _ => bail!("Unsupported unattended action on macOS"),
        }
    }

    #[cfg(target_os = "windows")]
    {
        match action {
            "open_autologin_settings" => spawn_detached_windows_system("netplwiz.exe", &[]).await,
            "open_sleep_settings" => {
                spawn_detached_windows_system("explorer.exe", &["ms-settings:powersleep"]).await
            }
            "open_lock_settings" => {
                spawn_detached_windows_system("explorer.exe", &["ms-settings:signinoptions"]).await
            }
            _ => bail!("Unsupported unattended action on Windows"),
        }
    }

    #[cfg(target_os = "linux")]
    {
        match action {
            "open_autologin_settings" => open_linux_settings(true).await,
            "open_sleep_settings" => open_linux_settings(false).await,
            _ => bail!("Unsupported unattended action on Linux"),
        }
    }

    #[cfg(not(any(target_os = "macos", target_os = "windows", target_os = "linux")))]
    {
        let _ = action;
        bail!("Unsupported platform")
    }
}

// ---------------------------------------------------------------------------
// Shared command runner
// ---------------------------------------------------------------------------

#[cfg(any(target_os = "macos", target_os = "linux", target_os = "windows"))]
async fn run_capture(program: &str, args: &[&str]) -> Option<(bool, String)> {
    let mut cmd = tokio::process::Command::new(program);
    cmd.args(args)
        .stdin(std::process::Stdio::null())
        .stdout(std::process::Stdio::piped())
        .stderr(std::process::Stdio::piped())
        .kill_on_drop(true);
    #[cfg(windows)]
    {
        cmd.creation_flags(0x08000000); // CREATE_NO_WINDOW
    }
    let output = tokio::time::timeout(Duration::from_secs(3), cmd.output())
        .await
        .ok()?
        .ok()?;
    Some((
        output.status.success(),
        String::from_utf8_lossy(&output.stdout).into_owned(),
    ))
}

// ---------------------------------------------------------------------------
// macOS
// ---------------------------------------------------------------------------

#[cfg(target_os = "macos")]
async fn inspect_macos(autostart: AutostartCheck) -> UnattendedStatus {
    let current_user = std::env::var("USER").ok().filter(|s| !s.is_empty());
    let (fde, login, pmset) = tokio::join!(
        run_capture("/usr/bin/fdesetup", &["status"]),
        run_capture(
            "/usr/bin/defaults",
            &[
                "read",
                "/Library/Preferences/com.apple.loginwindow",
                "autoLoginUser",
            ],
        ),
        run_capture("/usr/bin/pmset", &["-g", "custom"]),
    );

    let filevault_on = fde.and_then(|(_, out)| parse_macos_filevault(&out));
    let configured_user = login
        .filter(|(ok, _)| *ok)
        .map(|(_, out)| out.trim().to_owned())
        .filter(|s| !s.is_empty());

    let autologin = classify_macos_autologin(
        filevault_on,
        configured_user.as_deref(),
        current_user.as_deref(),
    );

    let (sleep_min, autorestart) = pmset
        .filter(|(ok, _)| *ok)
        .map(|(_, out)| parse_macos_pmset_ac(&out))
        .unwrap_or((None, None));
    let sleep = classify_sleep(sleep_min, autorestart);

    let mut actions = vec![
        "open_autologin_settings",
        "open_sleep_settings",
        "open_lock_settings",
    ];
    if autologin.blocker.as_deref() == Some("filevault") {
        actions.push("open_filevault_settings");
    }

    let commands = GuideCommands {
        autologin: None,
        sleep: Some("sudo pmset -c sleep 0 autorestart 1".to_owned()),
    };

    UnattendedStatus {
        platform: "macos",
        ready: overall_ready(autostart.state, autologin.state, sleep.state),
        autostart,
        autologin,
        sleep,
        actions,
        commands,
    }
}

#[cfg(target_os = "macos")]
async fn open_macos_url(urls: &[&str]) -> Result<()> {
    let mut last_error = None;
    for url in urls {
        let status = tokio::time::timeout(
            Duration::from_secs(5),
            tokio::process::Command::new("/usr/bin/open")
                .arg(url)
                .stdin(std::process::Stdio::null())
                .stdout(std::process::Stdio::null())
                .stderr(std::process::Stdio::null())
                .status(),
        )
        .await
        .context("Opening System Settings timed out")?;
        match status {
            Ok(code) if code.success() => return Ok(()),
            Ok(code) => last_error = Some(format!("open exited with {code}")),
            Err(err) => last_error = Some(err.to_string()),
        }
    }
    bail!(
        "Could not open System Settings: {}",
        last_error.unwrap_or_else(|| "unknown error".into())
    )
}

// ---------------------------------------------------------------------------
// Windows
// ---------------------------------------------------------------------------

#[cfg(target_os = "windows")]
async fn inspect_windows(mut autostart: AutostartCheck) -> UnattendedStatus {
    let service_running = crate::windows_service::is_running();
    let powercfg = run_capture(
        &windows_system_exe("powercfg.exe"),
        &["/query", "SCHEME_CURRENT", "SUB_SLEEP", "STANDBYIDLE"],
    )
    .await;
    let sleep_min = powercfg
        .filter(|(ok, _)| *ok)
        .and_then(|(_, out)| parse_windows_powercfg_ac_standby_seconds(&out))
        .map(seconds_to_minutes);
    let sleep = classify_sleep(sleep_min, None);

    let (autologin, actions) = if service_running {
        autostart.state = CheckState::Ready;
        autostart.recovery_task = Some(true);
        (
            AutologinCheck {
                state: CheckState::Ready,
                user: None,
                current_user: std::env::var("USERNAME").ok().filter(|s| !s.is_empty()),
                blocker: None,
                manager: Some("windows_service".into()),
                session: None,
            },
            vec!["open_sleep_settings", "open_lock_settings"],
        )
    } else {
        let current_user = std::env::var("USERNAME").ok().filter(|s| !s.is_empty());
        let (auto_admin, default_user, passwordless) = read_windows_autologin_reg();
        (
            classify_windows_autologin(
                auto_admin.as_deref(),
                default_user.as_deref(),
                current_user.as_deref(),
                passwordless,
            ),
            vec![
                "open_autologon_download",
                "open_autologin_settings",
                "open_sleep_settings",
                "open_lock_settings",
                "configure_recovery",
            ],
        )
    };
    let commands = GuideCommands {
        autologin: None,
        sleep: Some("powercfg /change standby-timeout-ac 0".to_owned()),
    };

    UnattendedStatus {
        platform: "windows",
        ready: overall_ready(autostart.state, autologin.state, sleep.state),
        autostart,
        autologin,
        sleep,
        actions,
        commands,
    }
}

#[cfg(target_os = "windows")]
fn windows_system_exe(name: &str) -> String {
    use std::{ffi::OsString, os::windows::ffi::OsStringExt};
    use windows_sys::Win32::System::SystemInformation::GetSystemDirectoryW;
    let mut buf = [0u16; 32768];
    // SAFETY: `buf` is writable for `buf.len()` UTF-16 code units.
    let len = unsafe { GetSystemDirectoryW(buf.as_mut_ptr(), buf.len() as u32) } as usize;
    if len > 0 && len < buf.len() {
        let dir = Path::new(&OsString::from_wide(&buf[..len])).join(name);
        return dir.to_string_lossy().into_owned();
    }
    name.to_owned()
}

#[cfg(target_os = "windows")]
async fn spawn_detached_windows_system(exe: &str, args: &[&str]) -> Result<()> {
    let program = if exe.eq_ignore_ascii_case("explorer.exe") {
        exe.to_owned()
    } else {
        windows_system_exe(exe)
    };
    let mut cmd = tokio::process::Command::new(program);
    cmd.args(args)
        .stdin(std::process::Stdio::null())
        .stdout(std::process::Stdio::null())
        .stderr(std::process::Stdio::null());
    cmd.spawn().context("Launch Windows settings tool")?;
    Ok(())
}

#[cfg(target_os = "windows")]
fn read_windows_autologin_reg() -> (Option<String>, Option<String>, Option<u32>) {
    use windows_sys::Win32::System::Registry::{
        HKEY_LOCAL_MACHINE, RRF_RT_REG_DWORD, RRF_RT_REG_SZ, RegGetValueW,
    };

    fn read_sz(subkey: &str, value: &str) -> Option<String> {
        let subkey_w: Vec<u16> = subkey.encode_utf16().chain([0]).collect();
        let value_w: Vec<u16> = value.encode_utf16().chain([0]).collect();
        let mut bytes: u32 = 0;
        // SAFETY: Querying size only with NUL-terminated UTF-16 strings.
        let rc = unsafe {
            RegGetValueW(
                HKEY_LOCAL_MACHINE,
                subkey_w.as_ptr(),
                value_w.as_ptr(),
                RRF_RT_REG_SZ,
                std::ptr::null_mut(),
                std::ptr::null_mut(),
                &mut bytes,
            )
        };
        if rc != 0 || bytes == 0 || bytes > 65536 {
            return None;
        }
        let mut buf = vec![0u16; (bytes as usize).div_ceil(2)];
        // SAFETY: `buf` holds at least `bytes` bytes for RegGetValueW.
        let rc = unsafe {
            RegGetValueW(
                HKEY_LOCAL_MACHINE,
                subkey_w.as_ptr(),
                value_w.as_ptr(),
                RRF_RT_REG_SZ,
                std::ptr::null_mut(),
                buf.as_mut_ptr().cast(),
                &mut bytes,
            )
        };
        if rc != 0 {
            return None;
        }
        let end = buf.iter().position(|&c| c == 0).unwrap_or(buf.len());
        Some(String::from_utf16_lossy(&buf[..end]).trim().to_owned())
    }

    fn read_dword(subkey: &str, value: &str) -> Option<u32> {
        let subkey_w: Vec<u16> = subkey.encode_utf16().chain([0]).collect();
        let value_w: Vec<u16> = value.encode_utf16().chain([0]).collect();
        let mut data: u32 = 0;
        let mut bytes: u32 = std::mem::size_of::<u32>() as u32;
        // SAFETY: `data` is a writable u32 and strings are NUL-terminated.
        let rc = unsafe {
            RegGetValueW(
                HKEY_LOCAL_MACHINE,
                subkey_w.as_ptr(),
                value_w.as_ptr(),
                RRF_RT_REG_DWORD,
                std::ptr::null_mut(),
                (&mut data as *mut u32).cast(),
                &mut bytes,
            )
        };
        (rc == 0).then_some(data)
    }

    let winlogon = r"SOFTWARE\Microsoft\Windows NT\CurrentVersion\Winlogon";
    let auto_admin = read_sz(winlogon, "AutoAdminLogon");
    let default_user = read_sz(winlogon, "DefaultUserName");
    let passwordless = read_dword(
        r"SOFTWARE\Microsoft\Windows NT\CurrentVersion\PasswordLess\Device",
        "DevicePasswordLessBuildVersion",
    );
    (auto_admin, default_user, passwordless)
}

// ---------------------------------------------------------------------------
// Linux
// ---------------------------------------------------------------------------

#[cfg(target_os = "linux")]
async fn inspect_linux(autostart: AutostartCheck) -> UnattendedStatus {
    let current_user = std::env::var("USER").ok().filter(|s| !s.is_empty());
    let session = std::env::var("XDG_SESSION_DESKTOP")
        .ok()
        .or_else(|| std::env::var("DESKTOP_SESSION").ok())
        .map(|s| s.trim().to_owned())
        .filter(|s| !s.is_empty());

    let dm = detect_linux_dm();
    let autologin = inspect_linux_autologin(dm, current_user.as_deref(), session.as_deref());
    let sleep = inspect_linux_sleep().await;

    let mut actions = Vec::new();
    if linux_settings_launcher().is_some() {
        actions.push("open_autologin_settings");
        actions.push("open_sleep_settings");
    }

    let commands = GuideCommands {
        autologin: Some(linux_autologin_snippet(dm, session.as_deref())),
        sleep: Some(
            "sudo systemctl mask sleep.target suspend.target hibernate.target hybrid-sleep.target"
                .to_owned(),
        ),
    };

    UnattendedStatus {
        platform: "linux",
        ready: overall_ready(autostart.state, autologin.state, sleep.state),
        autostart,
        autologin,
        sleep,
        actions,
        commands,
    }
}

#[cfg(target_os = "linux")]
fn detect_linux_dm() -> &'static str {
    if let Ok(target) = std::fs::read_link("/etc/systemd/system/display-manager.service") {
        let name = target
            .file_name()
            .and_then(|n| n.to_str())
            .unwrap_or_default()
            .to_ascii_lowercase();
        if name.contains("sddm") {
            return "sddm";
        }
        if name.contains("gdm") {
            return "gdm";
        }
        if name.contains("lightdm") {
            return "lightdm";
        }
    }
    if Path::new("/etc/sddm.conf").is_file() || Path::new("/etc/sddm.conf.d").is_dir() {
        return "sddm";
    }
    if Path::new("/etc/gdm3").is_dir() || Path::new("/etc/gdm").is_dir() {
        return "gdm";
    }
    if Path::new("/etc/lightdm").is_dir() {
        return "lightdm";
    }
    "unknown"
}

#[cfg(target_os = "linux")]
fn read_config_files(main_file: &Path, dropin_dir: Option<&Path>) -> Vec<String> {
    let mut contents = Vec::new();
    if let Ok(text) = std::fs::read_to_string(main_file) {
        contents.push(text);
    }
    if let Some(dir) = dropin_dir
        && let Ok(entries) = std::fs::read_dir(dir)
    {
        let mut paths: Vec<_> = entries
            .flatten()
            .map(|e| e.path())
            .filter(|p| p.is_file() && p.extension().and_then(|e| e.to_str()) == Some("conf"))
            .collect();
        paths.sort();
        for path in paths {
            if let Ok(text) = std::fs::read_to_string(path) {
                contents.push(text);
            }
        }
    }
    contents
}

#[cfg(target_os = "linux")]
fn inspect_linux_autologin(
    dm: &'static str,
    current_user: Option<&str>,
    session: Option<&str>,
) -> AutologinCheck {
    let configured = match dm {
        "sddm" => {
            let files = read_config_files(
                Path::new("/etc/sddm.conf"),
                Some(Path::new("/etc/sddm.conf.d")),
            );
            parse_linux_sddm_autologin(&files)
        }
        "gdm" => {
            let mut files = Vec::new();
            for candidate in [
                "/etc/gdm3/custom.conf",
                "/etc/gdm/custom.conf",
                "/etc/gdm3/daemon.conf",
                "/etc/gdm/daemon.conf",
            ] {
                if let Ok(text) = std::fs::read_to_string(candidate) {
                    files.push(text);
                }
            }
            parse_linux_gdm_autologin(&files)
        }
        "lightdm" => {
            let files = read_config_files(
                Path::new("/etc/lightdm/lightdm.conf"),
                Some(Path::new("/etc/lightdm/lightdm.conf.d")),
            );
            parse_linux_lightdm_autologin(&files)
        }
        _ => None,
    };

    classify_linux_autologin(dm, configured.as_deref(), current_user, session)
}

#[cfg(target_os = "linux")]
async fn inspect_linux_sleep() -> SleepCheck {
    let is_masked = |unit: &str| {
        std::fs::read_link(Path::new("/etc/systemd/system").join(unit))
            .is_ok_and(|target| target == Path::new("/dev/null"))
    };
    if is_masked("sleep.target") || is_masked("suspend.target") {
        return SleepCheck {
            state: CheckState::Ready,
            minutes: Some(0),
            autorestart_after_power_loss: None,
        };
    }

    if let Some((true, out)) = run_capture(
        "gsettings",
        &[
            "get",
            "org.gnome.settings-daemon.plugins.power",
            "sleep-inactive-ac-type",
        ],
    )
    .await
        && let Some(state) = parse_linux_gsettings_sleep(&out)
    {
        return SleepCheck {
            state,
            minutes: (state == CheckState::Ready).then_some(0),
            autorestart_after_power_loss: None,
        };
    }

    if let Some(home) = std::env::var_os("HOME") {
        let kde_power = Path::new(&home).join(".config/powermanagementprofilesrc");
        if let Ok(text) = std::fs::read_to_string(kde_power)
            && let Some(check) = parse_linux_kde_power(&text)
        {
            return check;
        }
    }

    SleepCheck {
        state: CheckState::Unknown,
        minutes: None,
        autorestart_after_power_loss: None,
    }
}

#[cfg(target_os = "linux")]
fn find_on_path(binary: &str) -> bool {
    std::env::var_os("PATH")
        .is_some_and(|path| std::env::split_paths(&path).any(|dir| dir.join(binary).is_file()))
}

#[cfg(target_os = "linux")]
fn linux_settings_launcher() -> Option<&'static str> {
    if find_on_path("systemsettings") {
        Some("systemsettings")
    } else if find_on_path("gnome-control-center") {
        Some("gnome-control-center")
    } else {
        None
    }
}

#[cfg(target_os = "linux")]
async fn open_linux_settings(autologin: bool) -> Result<()> {
    let launcher = linux_settings_launcher().context("No supported Linux settings app found")?;
    let panel = match (launcher, autologin) {
        ("systemsettings", true) => "kcm_sddm",
        ("systemsettings", false) => "kcm_powerdevilprofilesconfig",
        ("gnome-control-center", true) => "system",
        ("gnome-control-center", false) => "power",
        _ => bail!("Unsupported settings launcher"),
    };
    tokio::process::Command::new(launcher)
        .arg(panel)
        .stdin(std::process::Stdio::null())
        .stdout(std::process::Stdio::null())
        .stderr(std::process::Stdio::null())
        .spawn()
        .context("Launch Linux system settings")?;
    Ok(())
}

// ---------------------------------------------------------------------------
// Pure parsers & classifiers (tested across all platforms)
// ---------------------------------------------------------------------------

pub fn parse_macos_filevault(output: &str) -> Option<bool> {
    let lower = output.to_ascii_lowercase();
    if lower.contains("filevault is on") {
        Some(true)
    } else if lower.contains("filevault is off") {
        Some(false)
    } else {
        None
    }
}

pub fn classify_macos_autologin(
    filevault_on: Option<bool>,
    configured_user: Option<&str>,
    current_user: Option<&str>,
) -> AutologinCheck {
    let configured = configured_user.map(str::trim).filter(|s| !s.is_empty());
    let current = current_user.map(str::trim).filter(|s| !s.is_empty());

    if filevault_on == Some(true) {
        return AutologinCheck {
            state: CheckState::Blocked,
            user: configured.map(str::to_owned),
            current_user: current.map(str::to_owned),
            blocker: Some("filevault".to_owned()),
            manager: Some("macos".to_owned()),
            session: None,
        };
    }

    match (configured, current) {
        (Some(user), Some(cur)) if !user.eq_ignore_ascii_case(cur) => AutologinCheck {
            state: CheckState::ActionNeeded,
            user: Some(user.to_owned()),
            current_user: Some(cur.to_owned()),
            blocker: Some("other_user".to_owned()),
            manager: Some("macos".to_owned()),
            session: None,
        },
        (Some(user), _) => AutologinCheck {
            state: CheckState::Ready,
            user: Some(user.to_owned()),
            current_user: current.map(str::to_owned),
            blocker: None,
            manager: Some("macos".to_owned()),
            session: None,
        },
        (None, _) => AutologinCheck {
            state: CheckState::ActionNeeded,
            user: None,
            current_user: current.map(str::to_owned),
            blocker: None,
            manager: Some("macos".to_owned()),
            session: None,
        },
    }
}

pub fn parse_macos_pmset_ac(output: &str) -> (Option<u32>, Option<bool>) {
    let mut in_ac = false;
    let mut sleep = None;
    let mut autorestart = None;
    for raw in output.lines() {
        let trimmed = raw.trim();
        if trimmed.is_empty() {
            continue;
        }
        if !raw.starts_with(' ') && !raw.starts_with('\t') {
            in_ac = trimmed.eq_ignore_ascii_case("AC Power:");
            continue;
        }
        if !in_ac {
            continue;
        }
        let mut parts = trimmed.split_whitespace();
        let Some(key) = parts.next() else {
            continue;
        };
        let Some(val) = parts.next() else {
            continue;
        };
        if key == "sleep"
            && let Ok(minutes) = val.parse::<u32>()
        {
            sleep = Some(minutes);
        } else if key == "autorestart"
            && let Ok(flag) = val.parse::<u32>()
        {
            autorestart = Some(flag != 0);
        }
    }
    (sleep, autorestart)
}

pub fn classify_windows_autologin(
    auto_admin: Option<&str>,
    default_user: Option<&str>,
    current_user: Option<&str>,
    passwordless: Option<u32>,
) -> AutologinCheck {
    let enabled = auto_admin.map(str::trim) == Some("1");
    let configured = default_user.map(str::trim).filter(|s| !s.is_empty());
    let current = current_user.map(str::trim).filter(|s| !s.is_empty());

    fn strip_domain(name: &str) -> &str {
        let bare = name.rsplit_once('\\').map_or(name, |(_, bare)| bare);
        bare.split_once('@').map_or(bare, |(bare, _)| bare)
    }

    if enabled && let Some(user) = configured {
        if let Some(cur) = current
            && !strip_domain(user).eq_ignore_ascii_case(strip_domain(cur))
        {
            return AutologinCheck {
                state: CheckState::ActionNeeded,
                user: Some(user.to_owned()),
                current_user: Some(cur.to_owned()),
                blocker: Some("other_user".to_owned()),
                manager: Some("windows".to_owned()),
                session: None,
            };
        }
        return AutologinCheck {
            state: CheckState::Ready,
            user: Some(user.to_owned()),
            current_user: current.map(str::to_owned),
            blocker: None,
            manager: Some("windows".to_owned()),
            session: None,
        };
    }

    AutologinCheck {
        state: CheckState::ActionNeeded,
        user: configured.map(str::to_owned),
        current_user: current.map(str::to_owned),
        blocker: (passwordless == Some(2)).then(|| "passwordless".to_owned()),
        manager: Some("windows".to_owned()),
        session: None,
    }
}

/// Parse the Current AC Power Setting Index (seconds) from `powercfg /query SCHEME_CURRENT SUB_SLEEP STANDBYIDLE`.
/// Works across English, Chinese, and other Windows locales.
pub fn parse_windows_powercfg_ac_standby_seconds(output: &str) -> Option<u32> {
    let mut hex_values = Vec::new();
    for line in output.lines() {
        let Some((_, rhs)) = line.rsplit_once(':') else {
            continue;
        };
        let token = rhs.trim();
        let Some(hex) = token
            .strip_prefix("0x")
            .or_else(|| token.strip_prefix("0X"))
        else {
            continue;
        };
        if hex.len() != 8 || !hex.bytes().all(|b| b.is_ascii_hexdigit()) {
            continue;
        }
        let Ok(value) = u32::from_str_radix(hex, 16) else {
            continue;
        };
        if line.contains("AC Power Setting Index") || line.contains("交流电源设置索引") {
            return Some(value);
        }
        hex_values.push(value);
    }
    // Standard `powercfg /query` prints: Minimum (0), Maximum (1), Increment (2), AC (3), DC (4).
    hex_values.get(3).copied()
}

pub fn seconds_to_minutes(seconds: u32) -> u32 {
    if seconds == 0 {
        0
    } else {
        seconds.div_ceil(60)
    }
}

pub fn classify_sleep(
    minutes: Option<u32>,
    autorestart_after_power_loss: Option<bool>,
) -> SleepCheck {
    let state = match minutes {
        Some(0) => CheckState::Ready,
        Some(_) => CheckState::ActionNeeded,
        None => CheckState::Unknown,
    };
    SleepCheck {
        state,
        minutes,
        autorestart_after_power_loss,
    }
}

pub fn parse_linux_sddm_autologin(files: &[String]) -> Option<String> {
    let mut user = None;
    for text in files {
        let mut section = "";
        for raw in text.lines() {
            let line = raw.split('#').next().unwrap_or("").trim();
            if line.is_empty() {
                continue;
            }
            if let Some(name) = line.strip_prefix('[').and_then(|s| s.strip_suffix(']')) {
                section = name.trim();
                continue;
            }
            if section.eq_ignore_ascii_case("Autologin")
                && let Some((key, value)) = line.split_once('=')
                && key.trim().eq_ignore_ascii_case("User")
            {
                let v = value.trim();
                user = (!v.is_empty()).then(|| v.to_owned());
            }
        }
    }
    user
}

pub fn parse_linux_gdm_autologin(files: &[String]) -> Option<String> {
    let mut enabled = false;
    let mut user = None;
    for text in files {
        let mut section = "";
        for raw in text.lines() {
            let line = raw.split('#').next().unwrap_or("").trim();
            if line.is_empty() {
                continue;
            }
            if let Some(name) = line.strip_prefix('[').and_then(|s| s.strip_suffix(']')) {
                section = name.trim();
                continue;
            }
            if !section.eq_ignore_ascii_case("daemon") {
                continue;
            }
            if let Some((key, value)) = line.split_once('=') {
                let k = key.trim();
                let v = value.trim();
                if k.eq_ignore_ascii_case("AutomaticLoginEnable") {
                    enabled = v.eq_ignore_ascii_case("true") || v == "1";
                } else if k.eq_ignore_ascii_case("AutomaticLogin") {
                    user = (!v.is_empty()).then(|| v.to_owned());
                }
            }
        }
    }
    enabled.then_some(user).flatten()
}

pub fn parse_linux_lightdm_autologin(files: &[String]) -> Option<String> {
    let mut user = None;
    for text in files {
        let mut section = "";
        for raw in text.lines() {
            let line = raw.split('#').next().unwrap_or("").trim();
            if line.is_empty() {
                continue;
            }
            if let Some(name) = line.strip_prefix('[').and_then(|s| s.strip_suffix(']')) {
                section = name.trim();
                continue;
            }
            if (section.eq_ignore_ascii_case("Seat:*")
                || section.eq_ignore_ascii_case("SeatDefaults"))
                && let Some((key, value)) = line.split_once('=')
                && key.trim().eq_ignore_ascii_case("autologin-user")
            {
                let v = value.trim();
                user = (!v.is_empty()).then(|| v.to_owned());
            }
        }
    }
    user
}

pub fn classify_linux_autologin(
    dm: &str,
    configured_user: Option<&str>,
    current_user: Option<&str>,
    session: Option<&str>,
) -> AutologinCheck {
    let configured = configured_user.map(str::trim).filter(|s| !s.is_empty());
    let current = current_user.map(str::trim).filter(|s| !s.is_empty());
    let manager = Some(dm.to_owned());
    let session = session.map(str::to_owned);

    if dm == "unknown" {
        return AutologinCheck {
            state: CheckState::Unknown,
            user: None,
            current_user: current.map(str::to_owned),
            blocker: None,
            manager,
            session,
        };
    }

    match (configured, current) {
        (Some(user), Some(cur)) if user != cur => AutologinCheck {
            state: CheckState::ActionNeeded,
            user: Some(user.to_owned()),
            current_user: Some(cur.to_owned()),
            blocker: Some("other_user".to_owned()),
            manager,
            session,
        },
        (Some(user), _) => AutologinCheck {
            state: CheckState::Ready,
            user: Some(user.to_owned()),
            current_user: current.map(str::to_owned),
            blocker: None,
            manager,
            session,
        },
        (None, _) => AutologinCheck {
            state: CheckState::ActionNeeded,
            user: None,
            current_user: current.map(str::to_owned),
            blocker: None,
            manager,
            session,
        },
    }
}

pub fn parse_linux_gsettings_sleep(output: &str) -> Option<CheckState> {
    let value = output.trim().trim_matches('\'').to_ascii_lowercase();
    match value.as_str() {
        "nothing" | "blank" => Some(CheckState::Ready),
        "suspend" | "hibernate" | "interactive" | "shutdown" => Some(CheckState::ActionNeeded),
        _ => None,
    }
}

pub fn parse_linux_kde_power(text: &str) -> Option<SleepCheck> {
    let mut saw_ac = false;
    let mut in_ac_suspend = false;
    let mut suspend_section = false;
    let mut idle_ms: Option<u64> = None;

    for raw in text.lines() {
        let line = raw.trim();
        if line.is_empty() || line.starts_with('#') {
            continue;
        }
        if line.starts_with('[') {
            in_ac_suspend = line.eq_ignore_ascii_case("[AC][SuspendSession]");
            if line.eq_ignore_ascii_case("[AC]") || line.to_ascii_lowercase().starts_with("[ac][") {
                saw_ac = true;
            }
            if in_ac_suspend {
                suspend_section = true;
            }
            continue;
        }
        if in_ac_suspend
            && let Some((key, value)) = line.split_once('=')
            && key.trim().eq_ignore_ascii_case("idleTime")
            && let Ok(ms) = value.trim().parse::<u64>()
        {
            idle_ms = Some(ms);
        }
    }

    if !saw_ac {
        return None;
    }
    if !suspend_section || idle_ms == Some(0) {
        return Some(SleepCheck {
            state: CheckState::Ready,
            minutes: Some(0),
            autorestart_after_power_loss: None,
        });
    }
    let minutes = idle_ms.map(|ms| ((ms as u32).saturating_add(59_999)) / 60_000);
    Some(SleepCheck {
        state: CheckState::ActionNeeded,
        minutes,
        autorestart_after_power_loss: None,
    })
}

pub fn linux_autologin_snippet(dm: &str, session: Option<&str>) -> String {
    let safe_session = session
        .filter(|s| {
            !s.is_empty()
                && s.bytes()
                    .all(|b| b.is_ascii_alphanumeric() || matches!(b, b'-' | b'_' | b'.'))
        })
        .unwrap_or("plasma");
    match dm {
        "sddm" => format!(
            "sudo mkdir -p /etc/sddm.conf.d && printf '[Autologin]\\nUser=%s\\nSession={safe_session}\\n' \"$USER\" | sudo tee /etc/sddm.conf.d/cranibox-autologin.conf"
        ),
        "gdm" => {
            let path = if Path::new("/etc/gdm3/custom.conf").exists() {
                "/etc/gdm3/custom.conf"
            } else {
                "/etc/gdm/custom.conf"
            };
            format!(
                "# In {path} under [daemon]:\nAutomaticLoginEnable=true\nAutomaticLogin=$USER"
            )
        }
        "lightdm" => {
            "sudo mkdir -p /etc/lightdm/lightdm.conf.d && printf '[Seat:*]\\nautologin-user=%s\\n' \"$USER\" | sudo tee /etc/lightdm/lightdm.conf.d/50-cranibox-autologin.conf"
                .to_owned()
        }
        _ => "sudo loginctl enable-linger \"$USER\"".to_owned(),
    }
}

pub fn ensure_valid_action(action: &str) -> Result<()> {
    ensure!(
        matches!(
            action,
            "open_autologin_settings"
                | "open_filevault_settings"
                | "open_sleep_settings"
                | "open_lock_settings"
                | "open_autologon_download"
                | "configure_recovery"
        ),
        "Unknown unattended action"
    );
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn macos_parsers_handle_filevault_autologin_and_pmset() {
        assert_eq!(parse_macos_filevault("FileVault is On.\n"), Some(true));
        assert_eq!(parse_macos_filevault("FileVault is Off.\n"), Some(false));
        assert_eq!(parse_macos_filevault("Unknown"), None);

        let blocked = classify_macos_autologin(Some(true), None, Some("alice"));
        assert_eq!(blocked.state, CheckState::Blocked);
        assert_eq!(blocked.blocker.as_deref(), Some("filevault"));

        let ok = classify_macos_autologin(Some(false), Some("alice"), Some("alice"));
        assert_eq!(ok.state, CheckState::Ready);
        assert_eq!(ok.user.as_deref(), Some("alice"));

        let other = classify_macos_autologin(Some(false), Some("bob"), Some("alice"));
        assert_eq!(other.state, CheckState::ActionNeeded);
        assert_eq!(other.blocker.as_deref(), Some("other_user"));

        let pmset = "\
Battery Power:
 sleep                10
 autorestart          0
AC Power:
 displaysleep         10
 sleep                0
 autorestart          1
";
        assert_eq!(parse_macos_pmset_ac(pmset), (Some(0), Some(true)));
        let pmset_sleep = "AC Power:\n sleep                15\n autorestart          0\n";
        assert_eq!(parse_macos_pmset_ac(pmset_sleep), (Some(15), Some(false)));
    }

    #[test]
    fn windows_parsers_handle_registry_and_localized_powercfg() {
        let ready = classify_windows_autologin(
            Some("1"),
            Some(r"WORKGROUP\fliaping"),
            Some("fliaping"),
            Some(2),
        );
        assert_eq!(ready.state, CheckState::Ready);
        assert_eq!(ready.blocker, None);

        let blocked_ui =
            classify_windows_autologin(Some("0"), Some("fliaping"), Some("fliaping"), Some(2));
        assert_eq!(blocked_ui.state, CheckState::ActionNeeded);
        assert_eq!(blocked_ui.blocker.as_deref(), Some("passwordless"));

        let other = classify_windows_autologin(Some("1"), Some("admin"), Some("fliaping"), Some(0));
        assert_eq!(other.state, CheckState::ActionNeeded);
        assert_eq!(other.blocker.as_deref(), Some("other_user"));

        let powercfg_en = "\
Power Scheme GUID: 381b4222-f694-41f0-9685-ff5bb260df2e  (Balanced)
  Subgroup GUID: 238c9fa8-0aad-41ed-83f4-97be242c8f20  (Sleep)
    Power Setting GUID: 29f6c1db-86da-48c5-9fdb-f2b67b1f44da  (Sleep after)
      Minimum Possible Setting: 0x00000000
      Maximum Possible Setting: 0xffffffff
      Possible Settings increment: 0x00000001
      Possible Settings units: Seconds
    Current AC Power Setting Index: 0x00000708
    Current DC Power Setting Index: 0x00000384
";
        assert_eq!(
            parse_windows_powercfg_ac_standby_seconds(powercfg_en),
            Some(1800)
        );
        assert_eq!(seconds_to_minutes(1800), 30);
        assert_eq!(seconds_to_minutes(30), 1);
        assert_eq!(seconds_to_minutes(0), 0);

        let powercfg_zh = "\
电源方案 GUID: 381b4222-f694-41f0-9685-ff5bb260df2e  (平衡)
  子组 GUID: 238c9fa8-0aad-41ed-83f4-97be242c8f20  (睡眠)
    电源设置 GUID: 29f6c1db-86da-48c5-9fdb-f2b67b1f44da  (在此时间后睡眠)
      最小可能设置: 0x00000000
      最大可能设置: 0xffffffff
      可能设置增量: 0x00000001
      可能设置单位: 秒
    当前交流电源设置索引: 0x00000000
    当前直流电源设置索引: 0x00000384
";
        assert_eq!(
            parse_windows_powercfg_ac_standby_seconds(powercfg_zh),
            Some(0)
        );

        let powercfg_other_locale = "\
    Min: 0x00000000
    Max: 0xffffffff
    Inc: 0x00000001
    AC: 0x00000384
    DC: 0x0000012c
";
        assert_eq!(
            parse_windows_powercfg_ac_standby_seconds(powercfg_other_locale),
            Some(900)
        );
    }

    #[test]
    fn linux_parsers_handle_sddm_gdm_lightdm_and_power() {
        assert_eq!(
            parse_linux_sddm_autologin(&[
                "[Autologin]\nUser=alice\nSession=plasma\n".into(),
                "[Autologin]\nUser=bob\n".into(),
            ]),
            Some("bob".into())
        );
        assert_eq!(
            parse_linux_sddm_autologin(&[
                "[Autologin]\nUser=alice\n".into(),
                "[Autologin]\nUser=\n".into(),
            ]),
            None
        );

        assert_eq!(
            parse_linux_gdm_autologin(&[
                "[daemon]\n#AutomaticLoginEnable=true\nAutomaticLoginEnable=true\nAutomaticLogin=alice\n".into()
            ]),
            Some("alice".into())
        );
        assert_eq!(
            parse_linux_gdm_autologin(&[
                "[daemon]\nAutomaticLoginEnable=false\nAutomaticLogin=alice\n".into()
            ]),
            None
        );

        assert_eq!(
            parse_linux_lightdm_autologin(&["[Seat:*]\nautologin-user=alice\n".into()]),
            Some("alice".into())
        );

        assert_eq!(
            parse_linux_gsettings_sleep("'nothing'\n"),
            Some(CheckState::Ready)
        );
        assert_eq!(
            parse_linux_gsettings_sleep("'suspend'\n"),
            Some(CheckState::ActionNeeded)
        );

        let kde_off = "[AC]\nicon=battery\n";
        assert_eq!(
            parse_linux_kde_power(kde_off).map(|c| c.state),
            Some(CheckState::Ready)
        );
        let kde_on = "[AC][SuspendSession]\nidleTime=900000\n";
        let kde_check = parse_linux_kde_power(kde_on).unwrap();
        assert_eq!(kde_check.state, CheckState::ActionNeeded);
        assert_eq!(kde_check.minutes, Some(15));

        assert!(
            linux_autologin_snippet("sddm", Some("plasma;rm -rf /")).contains("Session=plasma")
        );
        assert!(
            linux_autologin_snippet("sddm", Some("plasmawayland"))
                .contains("Session=plasmawayland")
        );
    }

    #[test]
    fn overall_ready_requires_autostart_autologin_and_non_sleeping_ac() {
        assert!(overall_ready(
            CheckState::Ready,
            CheckState::Ready,
            CheckState::Ready
        ));
        assert!(overall_ready(
            CheckState::Ready,
            CheckState::Ready,
            CheckState::Unknown
        ));
        assert!(!overall_ready(
            CheckState::Ready,
            CheckState::Ready,
            CheckState::ActionNeeded
        ));
        assert!(!overall_ready(
            CheckState::Ready,
            CheckState::Blocked,
            CheckState::Ready
        ));
        assert!(!overall_ready(
            CheckState::ActionNeeded,
            CheckState::Ready,
            CheckState::Ready
        ));
    }

    #[test]
    fn action_allowlist_rejects_arbitrary_values() {
        assert!(ensure_valid_action("open_autologin_settings").is_ok());
        assert!(ensure_valid_action("open_autologon_download").is_ok());
        assert!(ensure_valid_action("open_filevault_settings").is_ok());
        assert!(ensure_valid_action("open_sleep_settings").is_ok());
        assert!(ensure_valid_action("open_lock_settings").is_ok());
        assert!(ensure_valid_action("configure_recovery").is_ok());
        assert!(ensure_valid_action("setup_virtual_display").is_err());
        assert!(ensure_valid_action("run_shell").is_err());
        assert!(ensure_valid_action("").is_err());
    }

    #[tokio::test]
    async fn inspect_runs_cleanly_on_current_platform() {
        let status = inspect(true, None).await;
        assert_eq!(status.platform, std::env::consts::OS);
        assert_eq!(status.autostart.state, CheckState::Ready);
    }
}
