//! Safe Rust FFI wrapper over the statically linked headless TailRemote host engine.
use anyhow::{Result, bail};
use std::{
    net::{Ipv4Addr, SocketAddr},
    path::Path,
};

#[cfg(has_tailremote_native)]
use std::ffi::{CStr, CString, c_char, c_int, c_void};

#[cfg(has_tailremote_native)]
unsafe extern "C" {
    fn tr_embedded_start(
        port: u16,
        web_dir: *const c_char,
        err_buf: *mut c_char,
        err_cap: usize,
    ) -> *mut c_void;
    fn tr_embedded_http_port(handle: *const c_void) -> u16;
    fn tr_embedded_has_udp_port(handle: *const c_void, udp_port: u16) -> c_int;
    fn tr_embedded_stop(handle: *mut c_void);
    fn tailrtc_is_active_local_port(port: u16) -> c_int;
}

/// Let Tokio serve the node while the macOS CLI handles display changes.
#[cfg(target_os = "macos")]
pub async fn with_display_events(
    service: impl Future<Output = Result<()>> + Send + 'static,
) -> Result<()> {
    #[cfg(has_tailremote_native)]
    {
        unsafe extern "C" {
            fn tr_embedded_prepare_events() -> bool;
            fn tr_embedded_next_event();
        }
        // The native guard also excludes callers already running a GUI loop.
        if matches!(
            tokio::runtime::Handle::current().runtime_flavor(),
            tokio::runtime::RuntimeFlavor::MultiThread
        ) && unsafe { tr_embedded_prepare_events() }
        {
            let task = tokio::spawn(service);
            while !task.is_finished() {
                // No await here: AppKit must stay on the original main thread.
                unsafe { tr_embedded_next_event() };
            }
            return task.await?;
        }
    }
    service.await
}

#[cfg(windows)]
pub fn setup_display_driver(check_only: bool) -> Result<i32> {
    #[cfg(all(has_tailremote_native, target_arch = "x86_64"))]
    {
        unsafe extern "C" {
            fn tr_embedded_setup_display_driver(
                zip: *const u8,
                len: usize,
                check_only: c_int,
                err: *mut c_char,
                cap: usize,
            ) -> i32;
        }
        const DRIVER: &[u8] =
            include_bytes!("../vendor/tailremote/windows/driver/MttVDD-26.12.3-x64.zip");
        let mut error = [0 as c_char; 1024];
        // SAFETY: the archive and the bounded, NUL-terminated output live through the call.
        let code = unsafe {
            tr_embedded_setup_display_driver(
                DRIVER.as_ptr(),
                DRIVER.len(),
                check_only.into(),
                error.as_mut_ptr(),
                error.len(),
            )
        };
        if code == 3 {
            let detail = unsafe { CStr::from_ptr(error.as_ptr()) }.to_string_lossy();
            bail!("{detail}");
        }
        Ok(code)
    }
    #[cfg(not(all(has_tailremote_native, target_arch = "x86_64")))]
    bail!("Bundled MttVDD requires the Windows x64 desktop build.")
}

#[cfg(windows)]
pub fn install_bundled_vdd_elevated() -> Result<()> {
    #[cfg(all(has_tailremote_native, target_arch = "x86_64"))]
    {
        unsafe extern "C" {
            fn tr_embedded_install_bundled_vdd_elevated(
                zip: *const u8,
                len: usize,
                err: *mut c_char,
                cap: usize,
            ) -> i32;
        }
        const DRIVER: &[u8] =
            include_bytes!("../vendor/tailremote/windows/driver/MttVDD-26.12.3-x64.zip");
        let mut error = [0 as c_char; 1024];
        // SAFETY: the static archive and bounded error buffer live through the call.
        let code = unsafe {
            tr_embedded_install_bundled_vdd_elevated(
                DRIVER.as_ptr(),
                DRIVER.len(),
                error.as_mut_ptr(),
                error.len(),
            )
        };
        if code != 0 {
            let detail = unsafe { CStr::from_ptr(error.as_ptr()) }.to_string_lossy();
            bail!(
                "{}",
                if detail.is_empty() {
                    format!("Bundled MttVDD installation failed (code {code})")
                } else {
                    detail.into_owned()
                }
            );
        }
        Ok(())
    }
    #[cfg(not(all(has_tailremote_native, target_arch = "x86_64")))]
    bail!("Bundled MttVDD requires the Windows x64 desktop build.")
}

#[cfg(windows)]
pub fn vdd_state() -> i32 {
    #[cfg(has_tailremote_native)]
    {
        unsafe extern "C" {
            fn tr_embedded_vdd_state() -> i32;
        }
        unsafe { tr_embedded_vdd_state() }
    }
    #[cfg(not(has_tailremote_native))]
    0
}

#[cfg(windows)]
pub fn ensure_sas_policy() -> bool {
    #[cfg(has_tailremote_native)]
    {
        unsafe extern "C" {
            fn tr_embedded_ensure_sas_policy() -> i32;
        }
        unsafe { tr_embedded_ensure_sas_policy() != 0 }
    }
    #[cfg(not(has_tailremote_native))]
    false
}

#[cfg(windows)]
pub fn invoke_send_sas() {
    #[cfg(has_tailremote_native)]
    {
        unsafe extern "C" {
            fn tr_embedded_invoke_send_sas();
        }
        unsafe { tr_embedded_invoke_send_sas() };
    }
}

#[cfg(windows)]
pub fn install_display_driver(package: &std::ffi::OsStr) -> i32 {
    #[cfg(has_tailremote_native)]
    {
        use std::os::windows::ffi::OsStrExt;
        unsafe extern "C" {
            fn tr_embedded_install_display_driver(package: *const u16) -> i32;
        }
        let path: Vec<_> = package.encode_wide().chain([0]).collect();
        // SAFETY: the native helper consumes the terminated path during this call.
        unsafe { tr_embedded_install_display_driver(path.as_ptr()) }
    }
    #[cfg(not(has_tailremote_native))]
    {
        let _ = package;
        3
    }
}

pub fn compiled_in() -> bool {
    cfg!(has_tailremote_native)
}

/// Process-wide check: true only if `port` is currently bound by an active TailRTC
/// WebRTC session inside this process. Used to strictly scope UDP-over-iroh tunneling.
pub fn is_active_local_port(port: u16) -> bool {
    #[cfg(has_tailremote_native)]
    {
        port > 0 && unsafe { tailrtc_is_active_local_port(port) != 0 }
    }
    #[cfg(not(has_tailremote_native))]
    {
        let _ = port;
        false
    }
}

pub struct EmbeddedHost {
    #[cfg(has_tailremote_native)]
    handle: *mut c_void,
    addr: SocketAddr,
}

// The underlying TailRemote handles manage their own synchronization across threads.
unsafe impl Send for EmbeddedHost {}
unsafe impl Sync for EmbeddedHost {}

impl EmbeddedHost {
    pub fn start(port: u16, state_dir: &Path) -> Result<Self> {
        #[cfg(has_tailremote_native)]
        {
            let web_dir = crate::web_assets::materialize(state_dir)?;
            let web_c = CString::new(web_dir.to_string_lossy().as_bytes())?;
            let mut err_buf = [0 as c_char; 512];
            let handle = unsafe {
                tr_embedded_start(port, web_c.as_ptr(), err_buf.as_mut_ptr(), err_buf.len())
            };
            Self::finish_start(handle, &err_buf)
        }
        #[cfg(not(has_tailremote_native))]
        {
            let _ = (port, state_dir);
            bail!(
                "This Cranibox build does not include the native TailRemote static engine for {}",
                std::env::consts::OS
            )
        }
    }

    /// Start the embedded TailRemote host in Windows SYSTEM console-service mode
    /// (supports login screen, lock screen, UAC prompts, SendSAS, and internal UDP port checks).
    #[cfg(windows)]
    pub fn start_console(port: u16, state_dir: &Path, internal_key: &str) -> Result<Self> {
        #[cfg(has_tailremote_native)]
        {
            unsafe extern "C" {
                fn tr_embedded_start_console(
                    port: u16,
                    web_dir: *const c_char,
                    internal_key: *const c_char,
                    err_buf: *mut c_char,
                    err_cap: usize,
                ) -> *mut c_void;
            }
            let web_dir = crate::web_assets::materialize(state_dir)?;
            let web_c = CString::new(web_dir.to_string_lossy().as_bytes())?;
            let key_c = CString::new(internal_key.as_bytes())?;
            let mut err_buf = [0 as c_char; 512];
            let handle = unsafe {
                tr_embedded_start_console(
                    port,
                    web_c.as_ptr(),
                    key_c.as_ptr(),
                    err_buf.as_mut_ptr(),
                    err_buf.len(),
                )
            };
            Self::finish_start(handle, &err_buf)
        }
        #[cfg(not(has_tailremote_native))]
        {
            let _ = (port, state_dir, internal_key);
            bail!(
                "This Cranibox build does not include the native TailRemote static engine for windows"
            )
        }
    }

    #[cfg(has_tailremote_native)]
    fn finish_start(handle: *mut c_void, err_buf: &[c_char; 512]) -> Result<Self> {
        if handle.is_null() {
            let msg = unsafe { CStr::from_ptr(err_buf.as_ptr()) }
                .to_string_lossy()
                .into_owned();
            bail!(
                "{}",
                if msg.is_empty() {
                    "Failed to start embedded TailRemote host".to_owned()
                } else {
                    msg
                }
            );
        }
        let bound_port = unsafe { tr_embedded_http_port(handle) };
        if bound_port == 0 {
            unsafe { tr_embedded_stop(handle) };
            bail!("Embedded TailRemote host reported invalid HTTP port 0");
        }
        Ok(Self {
            handle,
            addr: SocketAddr::from((Ipv4Addr::LOCALHOST, bound_port)),
        })
    }

    pub fn addr(&self) -> SocketAddr {
        self.addr
    }

    /// True if `udp_port` belongs to an active TailRTC WebRTC session in this process.
    pub fn has_udp_port(&self, udp_port: u16) -> bool {
        #[cfg(has_tailremote_native)]
        {
            unsafe { tr_embedded_has_udp_port(self.handle, udp_port) != 0 }
        }
        #[cfg(not(has_tailremote_native))]
        {
            let _ = udp_port;
            false
        }
    }
}

impl Drop for EmbeddedHost {
    fn drop(&mut self) {
        #[cfg(has_tailremote_native)]
        {
            if !self.handle.is_null() {
                unsafe { tr_embedded_stop(self.handle) };
                self.handle = std::ptr::null_mut();
            }
        }
    }
}

#[cfg(all(test, has_tailremote_native))]
mod tests {
    use super::*;
    use std::io::{Read, Write};
    use std::net::TcpStream;
    use std::time::Duration;

    fn http_get(addr: SocketAddr, path: &str) -> String {
        let mut stream = TcpStream::connect_timeout(&addr, Duration::from_secs(3)).unwrap();
        stream
            .set_read_timeout(Some(Duration::from_secs(3)))
            .unwrap();
        let req = format!("GET {path} HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
        stream.write_all(req.as_bytes()).unwrap();
        let mut resp = String::new();
        stream.read_to_string(&mut resp).unwrap();
        resp
    }

    fn http_post(addr: SocketAddr, path: &str) -> String {
        http_post_json(addr, path, "{}")
    }

    fn http_post_json(addr: SocketAddr, path: &str, payload: &str) -> String {
        let mut post = TcpStream::connect_timeout(&addr, Duration::from_secs(3)).unwrap();
        post.set_read_timeout(Some(Duration::from_secs(3))).unwrap();
        let req = format!(
            "POST {path} HTTP/1.1\r\nHost: localhost\r\nOrigin: http://localhost\r\nContent-Type: application/json\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{}",
            payload.len(),
            payload
        );
        post.write_all(req.as_bytes()).unwrap();
        let mut offer_resp = String::new();
        post.read_to_string(&mut offer_resp).unwrap();
        offer_resp
    }

    #[test]
    fn embedded_host_never_flags_loopback_proxy_as_same_device_and_serves_i18n() {
        let dir =
            std::env::temp_dir().join(format!("cranibox-tailremote-test-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        let host = EmbeddedHost::start(0, &dir).expect("start embedded TailRemote host");
        let addr = host.addr();

        // 1. /api/status must accept Host: localhost and report sameDevice=false
        let status_resp = http_get(addr, "/api/status");
        assert!(
            status_resp.starts_with("HTTP/1.1 200"),
            "unexpected /api/status response: {status_resp}"
        );
        let (_, body) = status_resp.split_once("\r\n\r\n").unwrap();
        let status: serde_json::Value = serde_json::from_str(body).unwrap();
        assert_eq!(
            status.get("sameDevice").and_then(|v| v.as_bool()),
            Some(false),
            "proxied loopback connection must never report sameDevice=true: {status}"
        );

        // 2. / must inline status with sameDevice=false and use relative asset paths
        let index_resp = http_get(addr, "/");
        assert!(index_resp.starts_with("HTTP/1.1 200"));
        assert!(index_resp.contains("src=\"app.js\""));
        assert!(index_resp.contains("\"sameDevice\":false"));

        assert_eq!(status["version"], "2.6.0");
        assert!(status.get("update").is_none());
        assert!(!index_resp.contains("updateButton"));
        for route in ["/api/update/check", "/api/update/install"] {
            let response = http_post(addr, route);
            assert!(response.starts_with("HTTP/1.1 404"), "{route}: {response}");
        }

        // 3. /i18n/zh-Hans.json must be served locally without external CDN access
        let i18n_resp = http_get(addr, "/i18n/zh-Hans.json");
        assert!(
            i18n_resp.starts_with("HTTP/1.1 200"),
            "unexpected /i18n/zh-Hans.json response: {i18n_resp}"
        );
        let (_, i18n_body) = i18n_resp.split_once("\r\n\r\n").unwrap();
        let i18n: serde_json::Value = serde_json::from_str(i18n_body).unwrap();
        assert!(i18n.get("conn.connecting").is_some());

        // 4. Web JS must preserve gateway prefix on display navigation (never replaceState('/display/...'))
        let app_js = http_get(addr, "/app.js");
        assert!(app_js.starts_with("HTTP/1.1 200"));
        assert!(!app_js.contains("replaceState(null, '', '/display/"));
        assert!(!app_js.contains("const path = '/display/"));

        // 5. POST /api/offer with Host: localhost + Origin: http://localhost must never return 403
        let offer_resp = http_post(addr, "/api/offer");
        assert!(
            offer_resp.starts_with("HTTP/1.1 400"),
            "expected 400 Invalid offer payload (not 403), got: {offer_resp}"
        );

        // 6. Privacy screen metadata, default-on flag, toolbar UI, and session guard
        assert!(index_resp.contains("id=\"privacyButton\""));
        assert!(i18n.get("toolbar.privacy").is_some());
        assert!(i18n.get("privacy.autoEnabledToast").is_some());
        assert!(i18n.get("privacy.localExitedToast").is_some());
        #[cfg(any(target_os = "macos", target_os = "windows"))]
        {
            assert_eq!(status["privacyScreenSupported"], true);
            assert_eq!(status["privacyScreenDefault"], true);
            assert_eq!(status["privacyLockOnDisconnect"], true);
            assert_eq!(status["privacyScreen"], false);
            let privacy_get = http_get(addr, "/api/privacy-screen");
            assert!(privacy_get.starts_with("HTTP/1.1 200"), "{privacy_get}");
            assert!(privacy_get.contains("\"supported\":true"));
            assert!(privacy_get.contains("\"defaultEnabled\":true"));
            assert!(privacy_get.contains("\"lockOnDisconnect\":true"));
            assert!(privacy_get.contains("\"enabled\":false"));
            assert!(privacy_get.contains("\"reason\""));
            let privacy_enable_no_session =
                http_post_json(addr, "/api/privacy-screen", "{\"enabled\":true}");
            assert!(
                privacy_enable_no_session.starts_with("HTTP/1.1 409"),
                "expected 409 without active session, got: {privacy_enable_no_session}"
            );
            let privacy_disable =
                http_post_json(addr, "/api/privacy-screen", "{\"enabled\":false}");
            assert!(
                privacy_disable.starts_with("HTTP/1.1 200"),
                "{privacy_disable}"
            );

            // 7. TailVision quality mode + CraniBox window scheduler + host cursor extension modules
            assert_eq!(status["supportsQualityMode"], true);
            assert_eq!(status["windowManagerSupported"], true);
            assert!(index_resp.contains("id=\"windowMoveButton\""));
            assert!(i18n.get("toolbar.windows").is_some());
            assert!(i18n.get("win.hintVirtual").is_some());
            let windows_get = http_get(addr, "/api/windows");
            assert!(windows_get.starts_with("HTTP/1.1 200"), "{windows_get}");
            let (_, win_body) = windows_get.split_once("\r\n\r\n").unwrap();
            let win_json: serde_json::Value = serde_json::from_str(win_body).unwrap();
            assert!(win_json.get("windows").and_then(|v| v.as_array()).is_some());
            assert!(http_get(addr, "/cranibox-host-cursor.js").starts_with("HTTP/1.1 200"));
            assert!(http_get(addr, "/cranibox-windows.js").starts_with("HTTP/1.1 200"));
        }

        drop(host);
        let _ = std::fs::remove_dir_all(&dir);
    }
}
