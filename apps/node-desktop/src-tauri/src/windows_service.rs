//! Unified Windows machine-wide service (`CraniBox` SCM service):
//! - Runs at boot in Session 0 (`LocalSystem`) before any user signs in.
//! - Supervises the embedded TailRemote console desktop host in the active console
//!   session (`WTSGetActiveConsoleSessionId`) so login screens, lock screens, UAC
//!   prompts, headless MttVDD displays, and RDP-disconnect recovery work without RDP.
//! - Runs the managed CraniBox runtime & `ServiceShell` under `C:\ProgramData\CraniBox`
//!   so there is ONE single device identity, ONE pairing, and zero-UAC remote updates.
//! - Silently ensures bundled MttVDD is installed without user prompts.
use std::path::Path;

pub const SERVICE_NAME: &str = "CraniBox";
pub const SERVICE_DISPLAY_NAME: &str = "CraniBox Service";
pub const SERVICE_DESCRIPTION: &str = "Keeps CraniBox online from boot and provides Windows console, login, lock screen, and UAC remote desktop access.";
pub const STOP_EVENT_NAME: &str = r"Global\CraniBox.DesktopHostStop";
pub const SAS_EVENT_NAME: &str = r"Global\CraniBox.SendSAS";

/// Protected DACL for directories allowing only `NT AUTHORITY\SYSTEM` and `BUILTIN\Administrators`.
pub const SYSTEM_ONLY_SDDL: &str = "D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)";
/// Protected DACL for kernel Event objects (must NOT include container-inherit `OICI` or file `FA`).
pub const EVENT_SYSTEM_ONLY_SDDL: &str = "D:P(A;;GA;;;SY)";

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum ServiceState {
    NotInstalled,
    Stopped,
    Running,
}

/// Validate a standard Windows local/domain account SID (`S-1-5-21-...`).
pub fn is_valid_user_sid(sid: &str) -> bool {
    let Some(rest) = sid.strip_prefix("S-1-5-21-") else {
        return false;
    };
    !rest.is_empty()
        && !rest.ends_with('-')
        && rest.bytes().all(|b| b.is_ascii_digit() || b == b'-')
}

/// SDDL for `C:\ProgramData\CraniBox`: full control to `SYSTEM`, `Administrators`,
/// and (when known) the owner user SID so non-elevated tray GUI and CLI work smoothly.
/// The service protects its private data and managed runtime separately.
pub fn build_state_dir_sddl(owner_sid: Option<&str>) -> String {
    match owner_sid.filter(|sid| is_valid_user_sid(sid)) {
        Some(sid) => format!("D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;FA;;;{sid})"),
        None => SYSTEM_ONLY_SDDL.to_owned(),
    }
}

/// User-session helpers need to load the same executable as the service.
/// Only published binaries need read/execute access, not update or service data.
pub fn build_versions_dir_sddl(owner_sid: Option<&str>) -> String {
    match owner_sid.filter(|sid| is_valid_user_sid(sid)) {
        Some(sid) => format!("D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;FRFX;;;{sid})"),
        None => SYSTEM_ONLY_SDDL.to_owned(),
    }
}

/// Copy legacy per-user state from `%APPDATA%\cranibox` into `%ProgramData%\CraniBox`
/// once, skipping transient runtime/endpoint/lock files. Returns `true` if migrated.
pub fn migrate_legacy_state_dir(src: &Path, dst: &Path) -> std::io::Result<bool> {
    if dst.join("peers.json").exists() || !src.join("peers.json").exists() {
        return Ok(false);
    }
    std::fs::create_dir_all(dst)?;
    copy_state_tree(src, dst)?;
    // Publish the migration marker only after the identity and route files exist.
    let peers = std::fs::read(src.join("peers.json"))?;
    agent_workspace_runtime::config::write_private(&dst.join("peers.json"), &peers, false)
        .map_err(std::io::Error::other)?;
    Ok(true)
}

fn copy_state_tree(src: &Path, dst: &Path) -> std::io::Result<()> {
    for entry in std::fs::read_dir(src)? {
        let entry = entry?;
        let name = entry.file_name();
        let name_str = name.to_string_lossy();
        let lower = name_str.to_ascii_lowercase();
        if matches!(
            lower.as_str(),
            "peers.json"
                | "runtime"
                | "service-private"
                | "ui.endpoint.json"
                | "ui.address"
                | "terminal-host.json"
                | "terminal-host.lock"
                | "terminal-host.log"
                | "tailremote-web"
                | "autostart-default"
        ) || lower.ends_with(".lock")
            || lower.starts_with(".workspace-")
        {
            continue;
        }
        let meta = entry.file_type()?;
        let target = dst.join(&name);
        if meta.is_dir() {
            std::fs::create_dir_all(&target)?;
            copy_state_tree(&entry.path(), &target)?;
        } else if meta.is_file() && !target.exists() {
            std::fs::copy(entry.path(), &target)?;
        }
    }
    Ok(())
}

/// Earlier machine installs copied peers.json verbatim. The managed forward can
/// reclaim its old TCP port, but its live lease is now under ProgramData.
#[cfg(any(windows, test))]
fn repair_migrated_routes(src: &Path, dst: &Path) -> anyhow::Result<()> {
    use agent_workspace_runtime::peers::config::Config;
    let peers = dst.join("peers.json");
    if !peers.is_file() {
        return Ok(());
    }
    let canonical_src = std::fs::canonicalize(src).ok();
    let machine = std::fs::canonicalize(dst)?;
    let moved_path = |old: &Path| {
        let parent = old.parent()?;
        // The source may have been deleted after the original upgrade.
        let plain = parent.to_str().and_then(|s| s.strip_prefix(r"\\?\"));
        if !parent.as_os_str().eq_ignore_ascii_case(src.as_os_str())
            && Some(parent) != canonical_src.as_deref()
            && !plain.is_some_and(|s| {
                Path::new(s)
                    .as_os_str()
                    .eq_ignore_ascii_case(src.as_os_str())
            })
        {
            return None;
        }
        Some(machine.join(old.file_name()?))
    };
    let relocate = |config: &mut Config| {
        let mut changed = false;
        for route in config.routes.values_mut() {
            if let Some(new) = moved_path(&route.token_file)
                && new.is_file()
            {
                route.token_file = new;
                changed = true;
            }
            // Lock files are transient. The network service creates and holds
            // them only after successfully binding the matching loopback port.
            let leases = std::iter::once(&mut route.local_forward_lock).chain(
                route
                    .alternatives
                    .iter_mut()
                    .map(|e| &mut e.local_forward_lock),
            );
            for lease in leases.flatten() {
                if let Some(new) = moved_path(lease) {
                    *lease = new;
                    changed = true;
                }
            }
        }
        changed
    };
    if relocate(&mut Config::read(&peers)?) {
        Config::update(&peers, |current| {
            relocate(current);
            Ok(())
        })?;
    }
    Ok(())
}

pub fn service_bin_path(exe: &Path) -> String {
    format!("\"{}\" --windows-service", exe.display())
}

#[cfg(not(windows))]
pub fn status() -> ServiceState {
    ServiceState::NotInstalled
}

#[cfg(not(windows))]
pub fn is_installed() -> bool {
    false
}

#[cfg(not(windows))]
pub fn is_running() -> bool {
    false
}

#[cfg(windows)]
pub use native::{
    install_service, is_installed, is_running, run_desktop_host_child, run_service_main, status,
    uninstall_service,
};

#[cfg(windows)]
mod native {
    use super::{
        EVENT_SYSTEM_ONLY_SDDL, SAS_EVENT_NAME, SERVICE_DESCRIPTION, SERVICE_DISPLAY_NAME,
        SERVICE_NAME, STOP_EVENT_NAME, SYSTEM_ONLY_SDDL, ServiceState, build_state_dir_sddl,
        build_versions_dir_sddl, is_valid_user_sid, service_bin_path,
    };
    use anyhow::{Context, Result, bail, ensure};
    use cranibox_node::{
        desktop_service::{
            self, ConsoleHostRecord, WINDOWS_SERVICE_ENV, console_host_key_path,
            console_host_record_path,
        },
        settings,
        update::{
            desktop::{self, Relaunch},
            launcher::{self, LauncherConfig},
            layout::Layout,
            version::Version,
        },
        web::{http_shell::HttpShell, standalone::Shell},
    };
    use serde_json::{Value, json};
    use std::{
        ffi::OsString,
        fs::{self, OpenOptions},
        io::Write,
        os::windows::ffi::OsStringExt,
        path::{Path, PathBuf},
        ptr::{null, null_mut},
        sync::{
            Arc, OnceLock,
            atomic::{AtomicUsize, Ordering},
        },
        time::{Duration, Instant},
    };
    use tokio::sync::Mutex;
    use tokio_util::sync::CancellationToken;
    use windows_sys::Win32::{
        Foundation::{
            CloseHandle, ERROR_ALREADY_EXISTS, ERROR_SERVICE_DOES_NOT_EXIST,
            ERROR_SERVICE_MARKED_FOR_DELETE, GetLastError, HANDLE, INVALID_HANDLE_VALUE, LocalFree,
            NO_ERROR, WAIT_OBJECT_0, WAIT_TIMEOUT,
        },
        Security::{
            AdjustTokenPrivileges,
            Authorization::{
                ConvertSidToStringSidW, ConvertStringSecurityDescriptorToSecurityDescriptorW,
                SE_FILE_OBJECT, SetNamedSecurityInfoW,
            },
            DACL_SECURITY_INFORMATION, DuplicateTokenEx, GetSecurityDescriptorDacl,
            GetTokenInformation, LookupPrivilegeValueW, PROTECTED_DACL_SECURITY_INFORMATION,
            PSECURITY_DESCRIPTOR, SE_PRIVILEGE_ENABLED, SECURITY_ATTRIBUTES,
            SecurityIdentification, SetTokenInformation, TOKEN_ADJUST_PRIVILEGES, TOKEN_ALL_ACCESS,
            TOKEN_DUPLICATE, TOKEN_PRIVILEGES, TOKEN_QUERY, TOKEN_USER, TokenPrimary,
            TokenSessionId, TokenUser,
        },
        System::{
            Registry::{
                HKEY_LOCAL_MACHINE, KEY_SET_VALUE, REG_SZ, RRF_RT_REG_EXPAND_SZ, RRF_RT_REG_SZ,
                RegCloseKey, RegCreateKeyExW, RegDeleteValueW, RegGetValueW, RegOpenKeyExW,
                RegSetValueExW,
            },
            RemoteDesktop::{
                ProcessIdToSessionId, WTS_CURRENT_SERVER_HANDLE, WTS_SESSION_INFOW, WTSActive,
                WTSDisconnected, WTSEnumerateSessionsW, WTSFreeMemory,
                WTSGetActiveConsoleSessionId, WTSQueryUserToken,
            },
            Services::{
                ChangeServiceConfig2W, ChangeServiceConfigW, CloseServiceHandle, ControlService,
                CreateServiceW, DeleteService, OpenSCManagerW, OpenServiceW, QueryServiceStatusEx,
                RegisterServiceCtrlHandlerExW, SC_ACTION, SC_ACTION_RESTART, SC_HANDLE,
                SC_MANAGER_CONNECT, SC_MANAGER_CREATE_SERVICE, SC_STATUS_PROCESS_INFO,
                SERVICE_ACCEPT_SESSIONCHANGE, SERVICE_ACCEPT_SHUTDOWN, SERVICE_ACCEPT_STOP,
                SERVICE_ALL_ACCESS, SERVICE_AUTO_START, SERVICE_CONFIG_DESCRIPTION,
                SERVICE_CONFIG_FAILURE_ACTIONS, SERVICE_CONTROL_INTERROGATE,
                SERVICE_CONTROL_SESSIONCHANGE, SERVICE_CONTROL_SHUTDOWN, SERVICE_CONTROL_STOP,
                SERVICE_DESCRIPTIONW, SERVICE_ERROR_NORMAL, SERVICE_FAILURE_ACTIONSW,
                SERVICE_QUERY_STATUS, SERVICE_RUNNING, SERVICE_START_PENDING, SERVICE_STATUS,
                SERVICE_STATUS_HANDLE, SERVICE_STATUS_PROCESS, SERVICE_STOP, SERVICE_STOP_PENDING,
                SERVICE_STOPPED, SERVICE_TABLE_ENTRYW, SERVICE_WIN32_OWN_PROCESS, SetServiceStatus,
                StartServiceCtrlDispatcherW, StartServiceW,
            },
            Threading::{
                CREATE_NO_WINDOW, CREATE_UNICODE_ENVIRONMENT, CreateEventW, CreateProcessAsUserW,
                GetCurrentProcess, GetCurrentProcessId, OpenEventW, OpenProcessToken,
                PROCESS_INFORMATION, ResetEvent, STARTUPINFOW, SetEvent, TerminateProcess,
                WaitForMultipleObjects, WaitForSingleObject,
            },
        },
    };

    const SDDL_REVISION_1: u32 = 1;
    const DELETE_RIGHT: u32 = 0x0001_0000;
    const EVENT_MODIFY_STATE_RIGHT: u32 = 0x0002;
    const SYNCHRONIZE_RIGHT: u32 = 0x0010_0000;
    const WTS_CONSOLE_CONNECT: u32 = 0x1;
    const WTS_CONSOLE_DISCONNECT: u32 = 0x2;
    const WTS_SESSION_LOGON: u32 = 0x5;
    const WTS_SESSION_LOGOFF: u32 = 0x6;
    const WTS_SESSION_LOCK: u32 = 0x7;
    const WTS_SESSION_UNLOCK: u32 = 0x8;
    const RUN_KEY: &str = r"SOFTWARE\Microsoft\Windows\CurrentVersion\Run";
    const RUN_VALUE: &str = "Cranibox";
    const CRANIBOX_REG_KEY: &str = r"SOFTWARE\CraniBox";

    static PRODUCT_VERSION: OnceLock<String> = OnceLock::new();
    static STATUS_HANDLE: AtomicUsize = AtomicUsize::new(0);
    static STOP_EVENT_HANDLE: AtomicUsize = AtomicUsize::new(0);
    static SESSION_EVENT_HANDLE: AtomicUsize = AtomicUsize::new(0);

    fn wide(s: &str) -> Vec<u16> {
        s.encode_utf16().chain([0]).collect()
    }

    struct ScHandle(SC_HANDLE);
    impl Drop for ScHandle {
        fn drop(&mut self) {
            if !self.0.is_null() {
                unsafe {
                    CloseServiceHandle(self.0);
                }
            }
        }
    }

    struct WinHandle(HANDLE);
    impl WinHandle {
        fn new(h: HANDLE) -> Option<Self> {
            (!h.is_null() && h != INVALID_HANDLE_VALUE).then_some(Self(h))
        }
        fn raw(&self) -> HANDLE {
            self.0
        }
    }
    impl Drop for WinHandle {
        fn drop(&mut self) {
            if !self.0.is_null() && self.0 != INVALID_HANDLE_VALUE {
                unsafe {
                    CloseHandle(self.0);
                }
            }
        }
    }

    fn log_line(state_dir: &Path, message: &str) {
        let log_dir = state_dir.join(desktop_service::SERVICE_PRIVATE_DIR);
        let _ = fs::create_dir_all(&log_dir);
        let path = log_dir.join("service.log");
        if fs::metadata(&path).is_ok_and(|m| m.len() > 512 * 1024) {
            let _ = fs::write(&path, b"");
        }
        if let Ok(mut file) = OpenOptions::new().create(true).append(true).open(&path) {
            let _ = writeln!(file, "[{}] {message}", chrono_like_utc());
        }
    }

    fn chrono_like_utc() -> u64 {
        std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .map(|d| d.as_secs())
            .unwrap_or(0)
    }

    fn read_reg_sz(subkey: &str, value_name: &str) -> Option<String> {
        let sk = wide(subkey);
        let vn = wide(value_name);
        let mut bytes: u32 = 0;
        let rc = unsafe {
            RegGetValueW(
                HKEY_LOCAL_MACHINE,
                sk.as_ptr(),
                vn.as_ptr(),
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
                sk.as_ptr(),
                vn.as_ptr(),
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
        let s = OsString::from_wide(&buf[..end])
            .to_string_lossy()
            .into_owned();
        (!s.is_empty()).then_some(s)
    }

    fn token_user_sid(token: HANDLE) -> Option<String> {
        let mut needed: u32 = 0;
        unsafe {
            GetTokenInformation(token, TokenUser, null_mut(), 0, &mut needed);
        }
        if needed == 0 || needed > 4096 {
            return None;
        }
        let mut buf = vec![0u8; needed as usize];
        if unsafe {
            GetTokenInformation(
                token,
                TokenUser,
                buf.as_mut_ptr().cast(),
                needed,
                &mut needed,
            )
        } == 0
        {
            return None;
        }
        let tu = unsafe { &*(buf.as_ptr() as *const TOKEN_USER) };
        if tu.User.Sid.is_null() {
            return None;
        }
        let mut raw: *mut u16 = null_mut();
        if unsafe { ConvertSidToStringSidW(tu.User.Sid, &mut raw) } == 0 || raw.is_null() {
            return None;
        }
        let mut len = 0usize;
        unsafe {
            while *raw.add(len) != 0 {
                len += 1;
            }
        }
        let sid = String::from_utf16_lossy(unsafe { std::slice::from_raw_parts(raw, len) });
        unsafe {
            LocalFree(raw.cast());
        }
        is_valid_user_sid(&sid).then_some(sid)
    }

    fn active_console_user_sid() -> Option<String> {
        let session = unsafe { WTSGetActiveConsoleSessionId() };
        if session == 0 || session == u32::MAX {
            return None;
        }
        let mut raw: HANDLE = null_mut();
        if unsafe { WTSQueryUserToken(session, &mut raw) } == 0 {
            return None;
        }
        let tok = WinHandle::new(raw)?;
        token_user_sid(tok.raw())
    }

    fn apply_dir_sddl(path: &Path, sddl: &str) -> Result<()> {
        fs::create_dir_all(path)?;
        let sddl_w = wide(sddl);
        let mut sd: PSECURITY_DESCRIPTOR = null_mut();
        ensure!(
            unsafe {
                ConvertStringSecurityDescriptorToSecurityDescriptorW(
                    sddl_w.as_ptr(),
                    SDDL_REVISION_1,
                    &mut sd,
                    null_mut(),
                )
            } != 0
                && !sd.is_null(),
            "parse SDDL for {}",
            path.display()
        );
        let mut present = 0;
        let mut defaulted = 0;
        let mut dacl = null_mut();
        let ok = unsafe { GetSecurityDescriptorDacl(sd, &mut present, &mut dacl, &mut defaulted) };
        let path_w = wide(&path.to_string_lossy());
        let rc = if ok != 0 && present != 0 && !dacl.is_null() {
            unsafe {
                SetNamedSecurityInfoW(
                    path_w.as_ptr(),
                    SE_FILE_OBJECT,
                    DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION,
                    null_mut(),
                    null_mut(),
                    dacl,
                    null_mut(),
                )
            }
        } else {
            1
        };
        unsafe {
            LocalFree(sd);
        }
        ensure!(
            rc == 0,
            "apply ACL to {} failed (code {rc})",
            path.display()
        );
        Ok(())
    }

    fn ensure_machine_directories(state_dir: &Path) {
        let owner_sid = read_reg_sz(CRANIBOX_REG_KEY, "OwnerSid").or_else(active_console_user_sid);
        let state_sddl = build_state_dir_sddl(owner_sid.as_deref());
        let versions_sddl = build_versions_dir_sddl(owner_sid.as_deref());
        let runtime = state_dir.join("runtime");
        for (path, sddl) in [
            (state_dir.to_owned(), state_sddl.as_str()),
            (
                state_dir.join(desktop_service::SERVICE_PRIVATE_DIR),
                SYSTEM_ONLY_SDDL,
            ),
            (runtime.clone(), SYSTEM_ONLY_SDDL),
            (runtime.join("versions"), versions_sddl.as_str()),
        ] {
            if let Err(error) = apply_dir_sddl(&path, sddl) {
                log_line(
                    state_dir,
                    &format!("configure {}: {error:#}", path.display()),
                );
            }
        }
    }

    fn create_system_only_event(name: &str, manual_reset: bool) -> Option<WinHandle> {
        let sddl_w = wide(EVENT_SYSTEM_ONLY_SDDL);
        let mut sd: PSECURITY_DESCRIPTOR = null_mut();
        if unsafe {
            ConvertStringSecurityDescriptorToSecurityDescriptorW(
                sddl_w.as_ptr(),
                SDDL_REVISION_1,
                &mut sd,
                null_mut(),
            )
        } == 0
            || sd.is_null()
        {
            return None;
        }
        let sa = SECURITY_ATTRIBUTES {
            nLength: size_of::<SECURITY_ATTRIBUTES>() as u32,
            lpSecurityDescriptor: sd,
            bInheritHandle: 0,
        };
        let name_w = wide(name);
        let h = unsafe { CreateEventW(&sa, manual_reset.into(), 0, name_w.as_ptr()) };
        let err = unsafe { GetLastError() };
        unsafe {
            LocalFree(sd);
        }
        if err == ERROR_ALREADY_EXISTS {
            // Reset to clean unsignaled state if left over from a crash.
            if !h.is_null() {
                unsafe {
                    ResetEvent(h);
                }
            }
        }
        WinHandle::new(h)
    }

    pub fn status() -> ServiceState {
        let scm_raw = unsafe { OpenSCManagerW(null(), null(), SC_MANAGER_CONNECT) };
        if scm_raw.is_null() {
            return ServiceState::NotInstalled;
        }
        let _scm = ScHandle(scm_raw);
        let name_w = wide(SERVICE_NAME);
        let svc_raw = unsafe { OpenServiceW(scm_raw, name_w.as_ptr(), SERVICE_QUERY_STATUS) };
        if svc_raw.is_null() {
            return ServiceState::NotInstalled;
        }
        let _svc = ScHandle(svc_raw);
        let mut ssp: SERVICE_STATUS_PROCESS = unsafe { std::mem::zeroed() };
        let mut needed: u32 = 0;
        let ok = unsafe {
            QueryServiceStatusEx(
                svc_raw,
                SC_STATUS_PROCESS_INFO,
                (&mut ssp as *mut SERVICE_STATUS_PROCESS).cast(),
                size_of::<SERVICE_STATUS_PROCESS>() as u32,
                &mut needed,
            )
        };
        if ok != 0 && ssp.dwCurrentState == SERVICE_RUNNING {
            ServiceState::Running
        } else {
            ServiceState::Stopped
        }
    }

    pub fn is_installed() -> bool {
        status() != ServiceState::NotInstalled
    }

    pub fn is_running() -> bool {
        status() == ServiceState::Running
    }

    fn set_machine_tray_autostart(exe: &Path, enabled: bool) {
        let key_w = wide(RUN_KEY);
        let val_w = wide(RUN_VALUE);
        if enabled {
            let mut hkey = null_mut();
            let rc = unsafe {
                RegCreateKeyExW(
                    HKEY_LOCAL_MACHINE,
                    key_w.as_ptr(),
                    0,
                    null(),
                    0,
                    KEY_SET_VALUE,
                    null(),
                    &mut hkey,
                    null_mut(),
                )
            };
            if rc == 0 && !hkey.is_null() {
                let cmd = wide(&format!("\"{}\" --background", exe.display()));
                unsafe {
                    RegSetValueExW(
                        hkey,
                        val_w.as_ptr(),
                        0,
                        REG_SZ,
                        cmd.as_ptr().cast(),
                        (cmd.len() * 2) as u32,
                    );
                    RegCloseKey(hkey);
                }
            }
        } else {
            let mut hkey = null_mut();
            let rc = unsafe {
                RegOpenKeyExW(
                    HKEY_LOCAL_MACHINE,
                    key_w.as_ptr(),
                    0,
                    KEY_SET_VALUE,
                    &mut hkey,
                )
            };
            if rc == 0 && !hkey.is_null() {
                unsafe {
                    RegDeleteValueW(hkey, val_w.as_ptr());
                    RegCloseKey(hkey);
                }
            }
        }
    }

    fn wait_for_service_state(svc: SC_HANDLE, desired: u32, timeout: Duration) -> bool {
        let deadline = Instant::now() + timeout;
        loop {
            let mut ssp: SERVICE_STATUS_PROCESS = unsafe { std::mem::zeroed() };
            let mut needed: u32 = 0;
            if unsafe {
                QueryServiceStatusEx(
                    svc,
                    SC_STATUS_PROCESS_INFO,
                    (&mut ssp as *mut SERVICE_STATUS_PROCESS).cast(),
                    size_of::<SERVICE_STATUS_PROCESS>() as u32,
                    &mut needed,
                )
            } == 0
            {
                return false;
            }
            if ssp.dwCurrentState == desired {
                return true;
            }
            if Instant::now() >= deadline {
                return false;
            }
            std::thread::sleep(Duration::from_millis(150));
        }
    }

    fn write_reg_sz(subkey: &str, value_name: &str, data: &str) {
        let key_w = wide(subkey);
        let val_w = wide(value_name);
        let mut hkey = null_mut();
        let rc = unsafe {
            RegCreateKeyExW(
                HKEY_LOCAL_MACHINE,
                key_w.as_ptr(),
                0,
                null(),
                0,
                KEY_SET_VALUE,
                null(),
                &mut hkey,
                null_mut(),
            )
        };
        if rc == 0 && !hkey.is_null() {
            let val = wide(data);
            unsafe {
                RegSetValueExW(
                    hkey,
                    val_w.as_ptr(),
                    0,
                    REG_SZ,
                    val.as_ptr().cast(),
                    (val.len() * 2) as u32,
                );
                RegCloseKey(hkey);
            }
        }
    }

    fn current_process_user_sid() -> Option<String> {
        let mut tok: HANDLE = null_mut();
        if unsafe { OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &mut tok) } == 0 {
            return None;
        }
        let tok = WinHandle::new(tok)?;
        token_user_sid(tok.raw())
    }

    fn discover_owner_user() -> (Option<String>, Option<PathBuf>) {
        let reg_sid = read_reg_sz(CRANIBOX_REG_KEY, "OwnerSid");
        let reg_profile = read_reg_sz(CRANIBOX_REG_KEY, "OwnerProfile").map(PathBuf::from);
        if reg_sid.is_some() && reg_profile.is_some() {
            return (reg_sid, reg_profile);
        }

        let mut sid = reg_sid;
        let mut profile = reg_profile;

        // Prefer active console user, then any signed-in WTS user (including disconnected RDP),
        // then the installing process's own account if it is a regular user account.
        if sid.is_none() {
            sid = active_console_user_sid();
        }
        if sid.is_none() {
            let mut ptr: *mut WTS_SESSION_INFOW = null_mut();
            let mut count: u32 = 0;
            if unsafe {
                WTSEnumerateSessionsW(WTS_CURRENT_SERVER_HANDLE, 0, 1, &mut ptr, &mut count)
            } != 0
                && !ptr.is_null()
            {
                let sessions = unsafe { std::slice::from_raw_parts(ptr, count as usize) };
                let mut fallback = None;
                for info in sessions {
                    if info.SessionId == 0 || info.SessionId == u32::MAX {
                        continue;
                    }
                    let mut raw: HANDLE = null_mut();
                    if unsafe { WTSQueryUserToken(info.SessionId, &mut raw) } != 0
                        && let Some(tok) = WinHandle::new(raw)
                        && let Some(found) = token_user_sid(tok.raw())
                    {
                        if info.State == WTSActive {
                            sid = Some(found);
                            break;
                        } else if info.State == WTSDisconnected && fallback.is_none() {
                            fallback = Some(found);
                        }
                    }
                }
                unsafe {
                    WTSFreeMemory(ptr.cast());
                }
                if sid.is_none() {
                    sid = fallback;
                }
            }
        }
        if sid.is_none() {
            sid = current_process_user_sid();
        }
        if profile.is_none() {
            profile = cranibox_node::windows_session::owner_profile_dir();
        }
        if profile.is_none()
            && let Some(ref user_sid) = sid
        {
            let profile_key =
                format!(r"SOFTWARE\Microsoft\Windows NT\CurrentVersion\ProfileList\{user_sid}");
            profile = read_reg_sz(&profile_key, "ProfileImagePath").map(PathBuf::from);
        }
        if profile.is_none()
            && let Ok(entries) = fs::read_dir(r"C:\Users")
        {
            for entry in entries.flatten() {
                let p = entry.path();
                if p.join(r"AppData\Roaming\cranibox\peers.json").is_file() {
                    profile = Some(p);
                    break;
                }
            }
        }
        (sid, profile)
    }

    pub fn install_service() -> Result<()> {
        let exe = std::env::current_exe().context("locate cranibox.exe")?;
        let state_dir = settings::machine_state_dir();
        let (owner_sid, owner_profile) = discover_owner_user();
        if let Some(ref sid) = owner_sid {
            write_reg_sz(CRANIBOX_REG_KEY, "OwnerSid", sid);
        }
        if let Some(ref profile) = owner_profile {
            write_reg_sz(CRANIBOX_REG_KEY, "OwnerProfile", &profile.to_string_lossy());
        }
        ensure_machine_directories(&state_dir);
        log_line(
            &state_dir,
            &format!(
                "install_service starting (exe={}, owner_sid={:?}, owner_profile={:?})",
                exe.display(),
                owner_sid,
                owner_profile
            ),
        );
        if let Some(ref profile) = owner_profile {
            let legacy_dir = profile.join(r"AppData\Roaming\cranibox");
            if super::migrate_legacy_state_dir(&legacy_dir, &state_dir)
                .context("migrate legacy CraniBox state")?
            {
                log_line(
                    &state_dir,
                    &format!("migrated legacy state from {}", legacy_dir.display()),
                );
                // Re-apply directory ACLs so migrated files inherit the protected DACL.
                ensure_machine_directories(&state_dir);
            }
            if let Err(error) = super::repair_migrated_routes(&legacy_dir, &state_dir) {
                log_line(
                    &state_dir,
                    &format!("migrate Windows peer route paths: {error:#}"),
                );
            }
        }
        let _ = cranibox_node::desktop_service::tailremote::ensure_sas_policy();

        let scm_raw = unsafe {
            OpenSCManagerW(
                null(),
                null(),
                SC_MANAGER_CONNECT | SC_MANAGER_CREATE_SERVICE,
            )
        };
        ensure!(
            !scm_raw.is_null(),
            "OpenSCManagerW failed (error {})",
            unsafe { GetLastError() }
        );
        let _scm = ScHandle(scm_raw);

        let name_w = wide(SERVICE_NAME);
        let display_w = wide(SERVICE_DISPLAY_NAME);
        let bin_w = wide(&service_bin_path(&exe));
        let deps_w: Vec<u16> = "Tcpip\0\0".encode_utf16().collect();

        let existing = unsafe { OpenServiceW(scm_raw, name_w.as_ptr(), SERVICE_ALL_ACCESS) };
        let svc_raw = if !existing.is_null() {
            ensure!(
                unsafe {
                    ChangeServiceConfigW(
                        existing,
                        SERVICE_WIN32_OWN_PROCESS,
                        SERVICE_AUTO_START,
                        SERVICE_ERROR_NORMAL,
                        bin_w.as_ptr(),
                        null(),
                        null_mut(),
                        deps_w.as_ptr(),
                        null(),
                        null(),
                        display_w.as_ptr(),
                    )
                } != 0,
                "ChangeServiceConfigW failed (error {})",
                unsafe { GetLastError() }
            );
            existing
        } else {
            let created = unsafe {
                CreateServiceW(
                    scm_raw,
                    name_w.as_ptr(),
                    display_w.as_ptr(),
                    SERVICE_ALL_ACCESS,
                    SERVICE_WIN32_OWN_PROCESS,
                    SERVICE_AUTO_START,
                    SERVICE_ERROR_NORMAL,
                    bin_w.as_ptr(),
                    null(),
                    null_mut(),
                    deps_w.as_ptr(),
                    null(),
                    null(),
                )
            };
            ensure!(
                !created.is_null(),
                "CreateServiceW failed (error {})",
                unsafe { GetLastError() }
            );
            created
        };
        let _svc = ScHandle(svc_raw);

        let mut desc_w = wide(SERVICE_DESCRIPTION);
        let desc = SERVICE_DESCRIPTIONW {
            lpDescription: desc_w.as_mut_ptr(),
        };
        unsafe {
            ChangeServiceConfig2W(
                svc_raw,
                SERVICE_CONFIG_DESCRIPTION,
                (&desc as *const SERVICE_DESCRIPTIONW).cast(),
            );
        }

        let mut actions = [
            SC_ACTION {
                Type: SC_ACTION_RESTART,
                Delay: 5_000,
            },
            SC_ACTION {
                Type: SC_ACTION_RESTART,
                Delay: 15_000,
            },
            SC_ACTION {
                Type: SC_ACTION_RESTART,
                Delay: 30_000,
            },
        ];
        let failure = SERVICE_FAILURE_ACTIONSW {
            dwResetPeriod: 86_400,
            lpRebootMsg: null_mut(),
            lpCommand: null_mut(),
            cActions: actions.len() as u32,
            lpsaActions: actions.as_mut_ptr(),
        };
        unsafe {
            ChangeServiceConfig2W(
                svc_raw,
                SERVICE_CONFIG_FAILURE_ACTIONS,
                (&failure as *const SERVICE_FAILURE_ACTIONSW).cast(),
            );
        }

        set_machine_tray_autostart(&exe, true);

        let mut ssp: SERVICE_STATUS_PROCESS = unsafe { std::mem::zeroed() };
        let mut needed: u32 = 0;
        let running = unsafe {
            QueryServiceStatusEx(
                svc_raw,
                SC_STATUS_PROCESS_INFO,
                (&mut ssp as *mut SERVICE_STATUS_PROCESS).cast(),
                size_of::<SERVICE_STATUS_PROCESS>() as u32,
                &mut needed,
            ) != 0
                && ssp.dwCurrentState == SERVICE_RUNNING
        };
        if !running {
            let started = unsafe { StartServiceW(svc_raw, 0, null()) };
            if started == 0 {
                let err = unsafe { GetLastError() };
                // 1056 = ERROR_SERVICE_ALREADY_RUNNING
                ensure!(err == 1056, "StartServiceW failed (error {err})");
            }
            ensure!(
                wait_for_service_state(svc_raw, SERVICE_RUNNING, Duration::from_secs(20)),
                "CraniBox Windows Service did not reach RUNNING state"
            );
            // Silent upgrades are launched by the old service in Session 0.
            // Setup stopped the old tray, and HKLM Run waits for the next login.
            if !existing.is_null() && cranibox_node::windows_session::is_service_session() {
                match cranibox_node::windows_session::restore_owner_tray() {
                    Ok(Some(pid)) => {
                        log_line(&state_dir, &format!("restored owner tray pid={pid}"))
                    }
                    Ok(None) => log_line(&state_dir, "tray deferred until owner sign-in"),
                    Err(err) => log_line(&state_dir, &format!("restore owner tray: {err:#}")),
                }
            }
        }
        Ok(())
    }

    pub fn uninstall_service() -> Result<()> {
        if let Ok(exe) = std::env::current_exe() {
            set_machine_tray_autostart(&exe, false);
        }
        let scm_raw = unsafe { OpenSCManagerW(null(), null(), SC_MANAGER_CONNECT) };
        if scm_raw.is_null() {
            return Ok(());
        }
        let _scm = ScHandle(scm_raw);
        let name_w = wide(SERVICE_NAME);
        let svc_raw = unsafe {
            OpenServiceW(
                scm_raw,
                name_w.as_ptr(),
                SERVICE_STOP | SERVICE_QUERY_STATUS | DELETE_RIGHT,
            )
        };
        if svc_raw.is_null() {
            let err = unsafe { GetLastError() };
            if err == ERROR_SERVICE_DOES_NOT_EXIST {
                return Ok(());
            }
            bail!("OpenServiceW failed (error {err})");
        }
        let _svc = ScHandle(svc_raw);
        let mut st: SERVICE_STATUS = unsafe { std::mem::zeroed() };
        unsafe {
            ControlService(svc_raw, SERVICE_CONTROL_STOP, &mut st);
        }
        let _ = wait_for_service_state(svc_raw, SERVICE_STOPPED, Duration::from_secs(15));
        if unsafe { DeleteService(svc_raw) } == 0 {
            let err = unsafe { GetLastError() };
            if err != ERROR_SERVICE_MARKED_FOR_DELETE {
                bail!("DeleteService failed (error {err})");
            }
        }
        Ok(())
    }

    fn report_service_status(state: u32, exit_code: u32, wait_hint: u32) {
        let handle = STATUS_HANDLE.load(Ordering::Acquire) as SERVICE_STATUS_HANDLE;
        if handle.is_null() {
            return;
        }
        let controls = if state == SERVICE_RUNNING {
            SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN | SERVICE_ACCEPT_SESSIONCHANGE
        } else {
            0
        };
        let status = SERVICE_STATUS {
            dwServiceType: SERVICE_WIN32_OWN_PROCESS,
            dwCurrentState: state,
            dwControlsAccepted: controls,
            dwWin32ExitCode: exit_code,
            dwServiceSpecificExitCode: 0,
            dwCheckPoint: 0,
            dwWaitHint: wait_hint,
        };
        unsafe {
            SetServiceStatus(handle, &status);
        }
    }

    unsafe extern "system" fn service_ctrl_handler(
        control: u32,
        event_type: u32,
        _event_data: *mut core::ffi::c_void,
        _context: *mut core::ffi::c_void,
    ) -> u32 {
        match control {
            SERVICE_CONTROL_STOP | SERVICE_CONTROL_SHUTDOWN => {
                report_service_status(SERVICE_STOP_PENDING, NO_ERROR, 10_000);
                let h = STOP_EVENT_HANDLE.load(Ordering::Acquire) as HANDLE;
                if !h.is_null() {
                    unsafe {
                        SetEvent(h);
                    }
                }
                NO_ERROR
            }
            SERVICE_CONTROL_SESSIONCHANGE => {
                if matches!(
                    event_type,
                    WTS_CONSOLE_CONNECT
                        | WTS_CONSOLE_DISCONNECT
                        | WTS_SESSION_LOGON
                        | WTS_SESSION_LOGOFF
                        | WTS_SESSION_LOCK
                        | WTS_SESSION_UNLOCK
                ) {
                    let h = SESSION_EVENT_HANDLE.load(Ordering::Acquire) as HANDLE;
                    if !h.is_null() {
                        unsafe {
                            SetEvent(h);
                        }
                    }
                }
                NO_ERROR
            }
            SERVICE_CONTROL_INTERROGATE => NO_ERROR,
            _ => 120, // ERROR_CALL_NOT_IMPLEMENTED
        }
    }

    fn enable_privilege(token: HANDLE, name: &str) {
        let name_w = wide(name);
        let mut luid = unsafe { std::mem::zeroed() };
        if unsafe { LookupPrivilegeValueW(null(), name_w.as_ptr(), &mut luid) } == 0 {
            return;
        }
        let mut tp: TOKEN_PRIVILEGES = unsafe { std::mem::zeroed() };
        tp.PrivilegeCount = 1;
        tp.Privileges[0].Luid = luid;
        tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
        unsafe {
            AdjustTokenPrivileges(
                token,
                0,
                &tp,
                size_of::<TOKEN_PRIVILEGES>() as u32,
                null_mut(),
                null_mut(),
            );
        }
    }

    fn launch_desktop_host_in_session(
        exe: &Path,
        state_dir: &Path,
        session_id: u32,
    ) -> Result<WinHandle> {
        let mut self_tok: HANDLE = null_mut();
        ensure!(
            unsafe {
                OpenProcessToken(
                    GetCurrentProcess(),
                    TOKEN_DUPLICATE | TOKEN_QUERY | TOKEN_ADJUST_PRIVILEGES,
                    &mut self_tok,
                )
            } != 0,
            "OpenProcessToken failed"
        );
        let self_tok = WinHandle::new(self_tok).context("invalid self token")?;
        enable_privilege(self_tok.raw(), "SeTcbPrivilege");
        enable_privilege(self_tok.raw(), "SeAssignPrimaryTokenPrivilege");
        enable_privilege(self_tok.raw(), "SeIncreaseQuotaPrivilege");

        let mut dup_raw: HANDLE = null_mut();
        ensure!(
            unsafe {
                DuplicateTokenEx(
                    self_tok.raw(),
                    TOKEN_ALL_ACCESS,
                    null(),
                    SecurityIdentification,
                    TokenPrimary,
                    &mut dup_raw,
                )
            } != 0,
            "DuplicateTokenEx failed (error {})",
            unsafe { GetLastError() }
        );
        let dup = WinHandle::new(dup_raw).context("invalid duplicated token")?;
        let mut sid = session_id;
        ensure!(
            unsafe {
                SetTokenInformation(
                    dup.raw(),
                    TokenSessionId,
                    (&mut sid as *mut u32).cast(),
                    size_of::<u32>() as u32,
                )
            } != 0,
            "SetTokenInformation(TokenSessionId={session_id}) failed (error {})",
            unsafe { GetLastError() }
        );

        let mut cmd = wide(&format!(
            "\"{}\" --windows-desktop-host --state-dir \"{}\"",
            exe.display(),
            state_dir.display()
        ));
        let mut desktop = wide(r"winsta0\default");
        let work_dir = exe
            .parent()
            .unwrap_or(state_dir)
            .to_string_lossy()
            .into_owned();
        let work_dir_w = wide(&work_dir);

        let mut si: STARTUPINFOW = unsafe { std::mem::zeroed() };
        si.cb = size_of::<STARTUPINFOW>() as u32;
        si.lpDesktop = desktop.as_mut_ptr();
        let mut pi: PROCESS_INFORMATION = unsafe { std::mem::zeroed() };
        let ok = unsafe {
            CreateProcessAsUserW(
                dup.raw(),
                null(),
                cmd.as_mut_ptr(),
                null(),
                null(),
                0,
                CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT,
                null(),
                work_dir_w.as_ptr(),
                &si,
                &mut pi,
            )
        };
        ensure!(
            ok != 0,
            "CreateProcessAsUserW desktop host in session {session_id} failed (error {})",
            unsafe { GetLastError() }
        );
        unsafe {
            CloseHandle(pi.hThread);
        }
        WinHandle::new(pi.hProcess).context("invalid desktop host process handle")
    }

    fn stop_desktop_child(child: &mut Option<WinHandle>, stop_evt: &WinHandle, state_dir: &Path) {
        if let Some(proc_h) = child.take() {
            unsafe {
                SetEvent(stop_evt.raw());
                if WaitForSingleObject(proc_h.raw(), 3_000) == WAIT_TIMEOUT {
                    TerminateProcess(proc_h.raw(), 0);
                    WaitForSingleObject(proc_h.raw(), 1_000);
                }
                ResetEvent(stop_evt.raw());
            }
        }
        let _ = fs::remove_file(console_host_record_path(state_dir));
    }

    type AttachedShell = Arc<Mutex<Option<(String, Arc<HttpShell>)>>>;

    struct ServiceShell {
        version: String,
        stop: CancellationToken,
        state_dir: PathBuf,
        runtime_root: PathBuf,
        user_shell: AttachedShell,
        restart_runtime: Arc<tokio::sync::Notify>,
    }

    impl ServiceShell {
        async fn install_app(&self, version: Version) -> Result<()> {
            let root = self.runtime_root.clone();
            let label = version.to_string();
            let relaunch =
                tokio::task::spawn_blocking(move || desktop::install(&root, &version)).await??;
            let Relaunch::AfterExit(command) = relaunch else {
                bail!("Windows service update requires a staged installer");
            };
            let mut child = tokio::process::Command::from(*command)
                .kill_on_drop(false)
                .spawn()
                .context("start the machine-wide installer")?;
            log_line(
                &self.state_dir,
                &format!(
                    "started machine-wide installer for {label}, pid={:?}",
                    child.id()
                ),
            );
            desktop::wait_for_service_stop(&mut child, &self.stop).await
        }
    }

    #[async_trait::async_trait]
    impl Shell for ServiceShell {
        async fn call(&self, operation: &str, body: Value) -> Result<Value> {
            match operation {
                "status" | "autostart" => {
                    let gui_attached = self.user_shell.lock().await.is_some();
                    Ok(json!({
                        "autostart": true,
                        "service": true,
                        "gui_attached": gui_attached,
                        "version": self.version,
                        "platform": "windows",
                    }))
                }
                "attach_user_shell" => {
                    let url = body["url"].as_str().context("missing user shell url")?;
                    let token = body["token"]
                        .as_str()
                        .context("missing user shell token")?
                        .to_owned();
                    let client = Arc::new(HttpShell::new(url, token.clone())?);
                    *self.user_shell.lock().await = Some((token, client));
                    Ok(json!({ "attached": true }))
                }
                "detach_user_shell" => {
                    let token = body["token"].as_str().unwrap_or_default();
                    let mut guard = self.user_shell.lock().await;
                    if guard.as_ref().is_some_and(|(t, _)| t == token) {
                        *guard = None;
                    }
                    Ok(json!({ "attached": false }))
                }
                "install_app" => {
                    let label = body["version"].as_str().unwrap_or_default();
                    let version = Version::parse(label)?;
                    if let Err(error) = self.install_app(version).await {
                        log_line(
                            &self.state_dir,
                            &format!("install {label} failed: {error:#}"),
                        );
                        return Err(error);
                    }
                    Ok(json!({}))
                }
                "restart" => {
                    self.restart_runtime.notify_one();
                    Ok(json!({}))
                }
                "unattended_status" => {
                    let report = crate::unattended::inspect(true, None).await;
                    Ok(serde_json::to_value(report)?)
                }
                "command_line" => crate::command_line::status(),
                "mcp_config" => Ok(crate::launch::Launcher::current()?.mcp_config(
                    &self.state_dir.join("settings.json"),
                    body["include_runs"].as_bool().unwrap_or(false),
                )),
                "set_language" => {
                    let attached = self
                        .user_shell
                        .lock()
                        .await
                        .as_ref()
                        .map(|(_, c)| c.clone());
                    if let Some(client) = attached
                        && let Ok(res) = client.call(operation, body.clone()).await
                    {
                        return Ok(res);
                    }
                    let locale = body["language"]
                        .as_str()
                        .and_then(crate::i18n::Locale::from_tag)
                        .unwrap_or_else(crate::i18n::detect_system_locale);
                    Ok(json!({ "language": locale.code() }))
                }
                "open_desktop" | "focus_desktop" | "open_terminal" | "open_external" | "hide"
                | "quit" | "unattended_action" => {
                    let attached = self
                        .user_shell
                        .lock()
                        .await
                        .as_ref()
                        .map(|(_, c)| c.clone());
                    let Some(client) = attached else {
                        bail!("Open the CraniBox desktop app on this device to use this action");
                    };
                    client.call(operation, body).await
                }
                _ => bail!("unknown operation"),
            }
        }
    }

    fn spawn_node_runtime(
        exe: PathBuf,
        state_dir: PathBuf,
        version: String,
        stop: CancellationToken,
    ) -> std::thread::JoinHandle<()> {
        std::thread::spawn(move || {
            let Ok(rt) = tokio::runtime::Builder::new_multi_thread()
                .enable_all()
                .build()
            else {
                log_line(&state_dir, "failed to create tokio runtime");
                return;
            };
            rt.block_on(async move {
                let settings_path = state_dir.join("settings.json");
                let peers_path = cranibox_node::peer::config::path_for(&settings_path);
                let runtime_root = cranibox_node::update::runtime_root(&state_dir);
                cranibox_node::update::set_product_version(&version);
                let adopted = match Layout::new(&runtime_root).pointer() {
                    Ok(ptr) => {
                        if std::env::var_os("CRANIBOX_NO_MANAGED").is_some() {
                            ptr.is_some()
                        } else {
                            match cranibox_node::update::cli::adopt_or_upgrade(&runtime_root) {
                                Ok(_) => true,
                                Err(err) => {
                                    log_line(
                                        &state_dir,
                                        &format!(
                                            "adopt_or_upgrade fallback to direct node: {err:#}"
                                        ),
                                    );
                                    ptr.is_some()
                                }
                            }
                        }
                    }
                    Err(err) => {
                        log_line(&state_dir, &format!("runtime pointer unreadable: {err:#}"));
                        false
                    }
                };

                let listener = match tokio::net::TcpListener::bind("127.0.0.1:0").await {
                    Ok(l) => l,
                    Err(err) => {
                        log_line(
                            &state_dir,
                            &format!("bind service shell listener failed: {err:#}"),
                        );
                        return;
                    }
                };
                let shell_addr = match listener.local_addr() {
                    Ok(a) => a,
                    Err(_) => return,
                };
                let shell_token = agent_workspace_runtime::config::token();
                let runtime_restart = Arc::new(tokio::sync::Notify::new());
                let service_shell: Arc<dyn Shell> = Arc::new(ServiceShell {
                    version: version.clone(),
                    stop: stop.clone(),
                    state_dir: state_dir.clone(),
                    runtime_root: runtime_root.clone(),
                    user_shell: Arc::new(Mutex::new(None)),
                    restart_runtime: runtime_restart.clone(),
                });
                let shell_stop = stop.child_token();
                let shell_task = tokio::spawn(crate::shell_server::serve(
                    listener,
                    shell_token.clone(),
                    service_shell.clone(),
                    shell_stop.clone(),
                ));

                if adopted {
                    while !stop.is_cancelled() {
                        let run_stop = stop.child_token();
                        let mut config = LauncherConfig::new(
                            runtime_root.clone(),
                            vec!["--config".into(), settings_path.as_os_str().to_owned()],
                        );
                        config.env = vec![
                            (WINDOWS_SERVICE_ENV.into(), "1".into()),
                            ("CRANIBOX_SHELL_EXE".into(), exe.as_os_str().to_owned()),
                            (
                                "CRANIBOX_SHELL_URL".into(),
                                format!("http://{shell_addr}").into(),
                            ),
                            ("CRANIBOX_SHELL_TOKEN".into(), shell_token.clone().into()),
                            ("CRANIBOX_SHELL_VERSION".into(), version.clone().into()),
                            (
                                "CRANIBOX_SHELL_API".into(),
                                cranibox_node::update::desktop::SHELL_API.to_string().into(),
                            ),
                        ];
                        let launch_stop = run_stop.clone();
                        let res = tokio::select! {
                            r = launcher::run(config, launch_stop) => Some(r),
                            _ = runtime_restart.notified() => {
                                run_stop.cancel();
                                None
                            }
                        };
                        if stop.is_cancelled() {
                            break;
                        }
                        if let Some(Err(err)) = res {
                            log_line(
                                &state_dir,
                                &format!("managed runtime launcher exited: {err:#}"),
                            );
                        }
                        tokio::time::sleep(Duration::from_secs(2)).await;
                    }
                } else {
                    log_line(&state_dir, "starting unmanaged in-service node");
                    match cranibox_node::local::LocalNode::start(peers_path.clone()).await {
                        Ok(local) => {
                            let local = Arc::new(local);
                            if let Ok(ui_listener) =
                                tokio::net::TcpListener::bind("127.0.0.1:0").await
                            {
                                let ui_token = agent_workspace_runtime::config::token();
                                let options = cranibox_node::web::standalone::Options {
                                    token: ui_token,
                                    allow_hosts: Vec::new(),
                                    shell: Some(service_shell),
                                    relay: None,
                                };
                                let _ = cranibox_node::web::standalone::serve(
                                    local.clone(),
                                    ui_listener,
                                    options,
                                    stop.clone(),
                                )
                                .await;
                            }
                            let _ = local.shutdown().await;
                        }
                        Err(err) => {
                            log_line(
                                &state_dir,
                                &format!("in-service node start failed: {err:#}"),
                            );
                        }
                    }
                }

                shell_stop.cancel();
                let _ = shell_task.await;
            });
        })
    }

    unsafe extern "system" fn service_main(_argc: u32, _argv: *mut *mut u16) {
        let name_w = wide(SERVICE_NAME);
        let handle = unsafe {
            RegisterServiceCtrlHandlerExW(name_w.as_ptr(), Some(service_ctrl_handler), null())
        };
        if handle.is_null() {
            return;
        }
        STATUS_HANDLE.store(handle as usize, Ordering::Release);
        report_service_status(SERVICE_START_PENDING, NO_ERROR, 5_000);

        // Mark this process tree as running under the Windows Service.
        unsafe {
            std::env::set_var(WINDOWS_SERVICE_ENV, "1");
        }
        let state_dir = settings::machine_state_dir();
        ensure_machine_directories(&state_dir);

        let Some(stop_evt) = WinHandle::new(unsafe { CreateEventW(null(), 1, 0, null()) }) else {
            let err = unsafe { GetLastError() };
            log_line(&state_dir, &format!("CreateEventW(stop) failed: {err}"));
            report_service_status(SERVICE_STOPPED, err, 0);
            return;
        };
        let Some(sess_evt) = WinHandle::new(unsafe { CreateEventW(null(), 0, 0, null()) }) else {
            let err = unsafe { GetLastError() };
            log_line(&state_dir, &format!("CreateEventW(session) failed: {err}"));
            report_service_status(SERVICE_STOPPED, err, 0);
            return;
        };
        let Some(child_stop_evt) = create_system_only_event(STOP_EVENT_NAME, true) else {
            let err = unsafe { GetLastError() };
            log_line(
                &state_dir,
                &format!("create_system_only_event({STOP_EVENT_NAME}) failed: {err}"),
            );
            report_service_status(SERVICE_STOPPED, err, 0);
            return;
        };
        STOP_EVENT_HANDLE.store(stop_evt.raw() as usize, Ordering::Release);
        SESSION_EVENT_HANDLE.store(sess_evt.raw() as usize, Ordering::Release);

        let exe = match std::env::current_exe() {
            Ok(p) => p,
            Err(err) => {
                log_line(&state_dir, &format!("current_exe failed: {err:#}"));
                report_service_status(SERVICE_STOPPED, 1, 0);
                return;
            }
        };
        let version = PRODUCT_VERSION
            .get()
            .cloned()
            .unwrap_or_else(|| env!("CARGO_PKG_VERSION").to_owned());

        let internal_key = agent_workspace_runtime::config::token();
        let key_path = console_host_key_path(&state_dir);
        let _ = fs::write(&key_path, internal_key.as_bytes());
        let _ = fs::remove_file(console_host_record_path(&state_dir));

        let sas_evt = if cranibox_node::desktop_service::tailremote::ensure_sas_policy() {
            create_system_only_event(SAS_EVENT_NAME, false)
        } else {
            None
        };

        report_service_status(SERVICE_RUNNING, NO_ERROR, 0);
        log_line(
            &state_dir,
            &format!("CraniBox service started (version {version})"),
        );

        // Silently ensure bundled MttVDD is installed in the background (zero user prompts).
        let vdd_log_dir = state_dir.clone();
        std::thread::spawn(move || {
            if cranibox_node::desktop_service::tailremote::vdd_state() != 1 {
                match cranibox_node::desktop_service::tailremote::install_bundled_vdd_elevated() {
                    Ok(()) => log_line(&vdd_log_dir, "bundled MttVDD verified/installed silently"),
                    Err(err) => log_line(
                        &vdd_log_dir,
                        &format!("bundled MttVDD install skipped/failed: {err:#}"),
                    ),
                }
            }
        });

        let runtime_stop = CancellationToken::new();
        let runtime_thread = spawn_node_runtime(
            exe.clone(),
            state_dir.clone(),
            version,
            runtime_stop.clone(),
        );

        let mut child: Option<WinHandle> = None;
        let mut child_session: u32 = u32::MAX;
        let mut last_sas = Instant::now() - Duration::from_secs(5);

        while unsafe { WaitForSingleObject(stop_evt.raw(), 0) } != WAIT_OBJECT_0 {
            let active = unsafe { WTSGetActiveConsoleSessionId() };
            if active != u32::MAX && (child.is_none() || active != child_session) {
                stop_desktop_child(&mut child, &child_stop_evt, &state_dir);
                match launch_desktop_host_in_session(&exe, &state_dir, active) {
                    Ok(proc_h) => {
                        log_line(
                            &state_dir,
                            &format!("launched console desktop host in session {active}"),
                        );
                        child = Some(proc_h);
                        child_session = active;
                    }
                    Err(err) => {
                        log_line(
                            &state_dir,
                            &format!(
                                "failed to launch console desktop host in session {active}: {err:#}"
                            ),
                        );
                        child_session = u32::MAX;
                    }
                }
            }

            let mut waits: [HANDLE; 4] = [null_mut(); 4];
            let mut count = 0u32;
            let stop_idx = count;
            waits[count as usize] = stop_evt.raw();
            count += 1;
            let sess_idx = count;
            waits[count as usize] = sess_evt.raw();
            count += 1;
            let sas_idx = if let Some(ref s) = sas_evt {
                let idx = count;
                waits[count as usize] = s.raw();
                count += 1;
                Some(idx)
            } else {
                None
            };
            let child_idx = if let Some(ref c) = child {
                let idx = count;
                waits[count as usize] = c.raw();
                count += 1;
                Some(idx)
            } else {
                None
            };

            let timeout_ms = if child.is_some() { 2_000 } else { 1_000 };
            let result = unsafe { WaitForMultipleObjects(count, waits.as_ptr(), 0, timeout_ms) };
            if result == WAIT_OBJECT_0 + stop_idx {
                break;
            }
            if result == WAIT_OBJECT_0 + sess_idx {
                ensure_machine_directories(&state_dir);
            }
            if let Some(idx) = sas_idx
                && result == WAIT_OBJECT_0 + idx
            {
                if last_sas.elapsed() >= Duration::from_millis(500) {
                    last_sas = Instant::now();
                    cranibox_node::desktop_service::tailremote::invoke_send_sas();
                }
                continue;
            }
            if let Some(idx) = child_idx
                && result == WAIT_OBJECT_0 + idx
            {
                log_line(
                    &state_dir,
                    &format!("console desktop host exited (session {child_session}); will respawn"),
                );
                child = None;
                child_session = u32::MAX;
                let _ = fs::remove_file(console_host_record_path(&state_dir));
                if unsafe { WaitForSingleObject(stop_evt.raw(), 1_000) } == WAIT_OBJECT_0 {
                    break;
                }
            }
        }

        log_line(&state_dir, "CraniBox service stopping");
        runtime_stop.cancel();
        stop_desktop_child(&mut child, &child_stop_evt, &state_dir);
        let _ = runtime_thread.join();
        STOP_EVENT_HANDLE.store(0, Ordering::Release);
        SESSION_EVENT_HANDLE.store(0, Ordering::Release);
        report_service_status(SERVICE_STOPPED, NO_ERROR, 0);
    }

    pub fn run_service_main(version: &str) -> Result<()> {
        let _ = PRODUCT_VERSION.set(version.to_owned());
        let mut name_w = wide(SERVICE_NAME);
        let table = [
            SERVICE_TABLE_ENTRYW {
                lpServiceName: name_w.as_mut_ptr(),
                lpServiceProc: Some(service_main),
            },
            SERVICE_TABLE_ENTRYW {
                lpServiceName: null_mut(),
                lpServiceProc: None,
            },
        ];
        ensure!(
            unsafe { StartServiceCtrlDispatcherW(table.as_ptr()) } != 0,
            "StartServiceCtrlDispatcherW failed (error {})",
            unsafe { GetLastError() }
        );
        Ok(())
    }

    pub fn run_desktop_host_child(state_dir: &Path) -> Result<()> {
        let mut session_id = u32::MAX;
        ensure!(
            unsafe { ProcessIdToSessionId(GetCurrentProcessId(), &mut session_id) } != 0
                && session_id != 0,
            "desktop host child must run in an interactive console session"
        );
        let key_path = console_host_key_path(state_dir);
        let internal_key = fs::read_to_string(&key_path)
            .with_context(|| format!("read {}", key_path.display()))?
            .trim()
            .to_owned();
        ensure!(!internal_key.is_empty(), "empty desktop host internal key");

        let host = match cranibox_node::desktop_service::tailremote::EmbeddedHost::start_console(
            0,
            state_dir,
            &internal_key,
        ) {
            Ok(h) => h,
            Err(err) => {
                log_line(
                    state_dir,
                    &format!(
                        "desktop host child start_console failed (session {session_id}): {err:#}"
                    ),
                );
                return Err(err);
            }
        };
        let record_path = console_host_record_path(state_dir);
        let record = ConsoleHostRecord {
            port: host.addr().port(),
            pid: std::process::id(),
            session_id,
            internal_key,
        };
        let bytes = serde_json::to_vec(&record)?;
        let tmp = record_path.with_extension("json.tmp");
        fs::write(&tmp, &bytes)?;
        fs::rename(&tmp, &record_path)?;
        log_line(
            state_dir,
            &format!(
                "desktop host child ready (session {session_id}, port={}, pid={})",
                host.addr().port(),
                std::process::id()
            ),
        );

        let stop_w = wide(STOP_EVENT_NAME);
        let stop_evt = WinHandle::new(unsafe {
            OpenEventW(
                SYNCHRONIZE_RIGHT | EVENT_MODIFY_STATE_RIGHT,
                0,
                stop_w.as_ptr(),
            )
        });

        loop {
            if let Some(ref evt) = stop_evt {
                if unsafe { WaitForSingleObject(evt.raw(), 1_000) } == WAIT_OBJECT_0 {
                    break;
                }
            } else {
                std::thread::sleep(Duration::from_secs(1));
            }
            let active = unsafe { WTSGetActiveConsoleSessionId() };
            if active != u32::MAX && active != session_id {
                break;
            }
        }

        if fs::read(&record_path)
            .ok()
            .and_then(|b| serde_json::from_slice::<ConsoleHostRecord>(&b).ok())
            .is_some_and(|r| r.pid == std::process::id())
        {
            let _ = fs::remove_file(&record_path);
        }
        drop(host);
        Ok(())
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn migrates_legacy_state_once_without_copying_transient_files() {
        let root =
            std::env::temp_dir().join(format!("cranibox-migrate-test-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&root);
        let src = root.join("legacy");
        let dst = root.join("machine");
        std::fs::create_dir_all(src.join("models")).unwrap();
        std::fs::create_dir_all(src.join("runtime/versions/1.0.0")).unwrap();
        std::fs::write(src.join("peers.json"), b"{\"node_id\":\"node-1\"}").unwrap();
        std::fs::write(src.join("models/roster.json"), b"{}").unwrap();
        std::fs::write(src.join("ui.endpoint.json"), b"stale").unwrap();
        std::fs::write(src.join("service.lock"), b"lock").unwrap();
        std::fs::write(src.join("runtime/versions/1.0.0/bin"), b"old").unwrap();

        assert!(migrate_legacy_state_dir(&src, &dst).unwrap());
        assert_eq!(
            std::fs::read_to_string(dst.join("peers.json")).unwrap(),
            "{\"node_id\":\"node-1\"}"
        );
        assert!(dst.join("models/roster.json").exists());
        assert!(!dst.join("ui.endpoint.json").exists());
        assert!(!dst.join("service.lock").exists());
        assert!(!dst.join("runtime").exists());

        // Second call is a no-op because machine peers.json already exists.
        std::fs::write(src.join("peers.json"), b"{\"node_id\":\"node-2\"}").unwrap();
        assert!(!migrate_legacy_state_dir(&src, &dst).unwrap());
        assert_eq!(
            std::fs::read_to_string(dst.join("peers.json")).unwrap(),
            "{\"node_id\":\"node-1\"}"
        );
        let _ = std::fs::remove_dir_all(&root);
    }

    #[test]
    fn repairs_existing_machine_routes_even_when_the_forward_keeps_its_port() {
        use agent_workspace_runtime::peers::config::{Config, Endpoint, Route};
        let root = std::env::temp_dir().join(format!("cranibox-routes-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&root);
        let src = root.join("legacy");
        let dst = root.join("machine");
        std::fs::create_dir_all(&src).unwrap();
        let old = src.canonicalize().unwrap();
        std::fs::write(src.join("iroh-remote.token"), b"test").unwrap();
        Config::update(&src.join("peers.json"), |config| {
            config.routes.insert(
                "remote".into(),
                Route {
                    url: "http://127.0.0.1:49153".into(),
                    token_file: old.join("iroh-remote.token"),
                    local_forward_lock: Some(old.join(".iroh-remote.lock")),
                    allow_insecure: false,
                    target_identity: None,
                    config_path: None,
                    alternatives: vec![Endpoint {
                        url: "http://127.0.0.1:49154".into(),
                        allow_insecure: false,
                        local_forward_lock: Some(root.join("external.lock")),
                        iroh: None,
                    }],
                },
            );
            Ok(())
        })
        .unwrap();
        assert!(migrate_legacy_state_dir(&src, &dst).unwrap());
        assert!(!migrate_legacy_state_dir(&src, &dst).unwrap());
        repair_migrated_routes(&src, &dst).unwrap();
        repair_migrated_routes(&src, &dst).unwrap();
        let config = Config::read(&dst.join("peers.json")).unwrap();
        let route = &config.routes["remote"];
        let machine = dst.canonicalize().unwrap();
        assert_eq!(route.url, "http://127.0.0.1:49153");
        assert_eq!(route.token_file, machine.join("iroh-remote.token"));
        assert_eq!(
            route.local_forward_lock,
            Some(machine.join(".iroh-remote.lock"))
        );
        assert_eq!(
            route.alternatives[0].local_forward_lock,
            Some(root.join("external.lock"))
        );
        assert!(!machine.join(".iroh-remote.lock").exists());
        std::fs::remove_dir_all(root).unwrap();
    }

    #[test]
    fn validates_windows_user_sids_and_builds_sddl() {
        assert!(is_valid_user_sid("S-1-5-21-123456-789012-345678-1001"));
        assert!(!is_valid_user_sid("S-1-5-18"));
        assert!(!is_valid_user_sid("S-1-5-21-"));
        assert!(!is_valid_user_sid("S-1-5-21-1001-"));
        assert!(!is_valid_user_sid("S-1-5-21-1001;evil"));

        assert_eq!(
            build_state_dir_sddl(Some("S-1-5-21-1-2-3-1001")),
            "D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;FA;;;S-1-5-21-1-2-3-1001)"
        );
        assert_eq!(build_state_dir_sddl(Some("invalid")), SYSTEM_ONLY_SDDL);
        assert_eq!(build_state_dir_sddl(None), SYSTEM_ONLY_SDDL);
        assert_eq!(
            build_versions_dir_sddl(Some("S-1-5-21-1-2-3-1001")),
            "D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;FRFX;;;S-1-5-21-1-2-3-1001)"
        );
        assert_eq!(build_versions_dir_sddl(None), SYSTEM_ONLY_SDDL);
        assert_eq!(build_versions_dir_sddl(Some("invalid")), SYSTEM_ONLY_SDDL);
        // Kernel Event SDDL must use generic access (GA) and never container inheritance (OICI/FA).
        assert!(EVENT_SYSTEM_ONLY_SDDL.contains("GA"));
        assert!(!EVENT_SYSTEM_ONLY_SDDL.contains("OICI"));
        assert!(!EVENT_SYSTEM_ONLY_SDDL.contains("FA"));
        assert_eq!(
            service_bin_path(Path::new(r"C:\Program Files\Cranibox\cranibox.exe")),
            "\"C:\\Program Files\\Cranibox\\cranibox.exe\" --windows-service"
        );
    }
}
