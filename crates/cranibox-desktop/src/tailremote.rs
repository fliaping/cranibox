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
        #[cfg(not(has_tailremote_native))]
        {
            let _ = (port, state_dir);
            bail!(
                "This Cranibox build does not include the native TailRemote static engine for {}",
                std::env::consts::OS
            )
        }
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
        let mut post = TcpStream::connect_timeout(&addr, Duration::from_secs(3)).unwrap();
        post.set_read_timeout(Some(Duration::from_secs(3))).unwrap();
        let payload = "{}";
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

        assert_eq!(status["version"], "2.5.1");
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

        drop(host);
        let _ = std::fs::remove_dir_all(&dir);
    }
}

/// Service and console host entry points are used only by the separate SCM image.
#[cfg(all(windows, has_tailremote_native))]
pub mod console {
    unsafe extern "C" {
        fn cb_console_service() -> i32;
        fn cb_console_start() -> i32;
        fn cb_console_poll() -> i32;
    }
    pub fn service() -> i32 {
        unsafe { cb_console_service() }
    }
    pub fn start() -> bool {
        unsafe { cb_console_start() != 0 }
    }
    pub fn poll() -> bool {
        unsafe { cb_console_poll() != 0 }
    }
}

#[cfg(all(windows, not(has_tailremote_native)))]
pub mod console {
    pub fn service() -> i32 {
        50
    }
    pub fn start() -> bool {
        false
    }
    pub fn poll() -> bool {
        false
    }
}

pub fn console_api(method: &str, path: &str, body: &[u8]) -> Option<(u16, Vec<u8>)> {
    #[cfg(all(windows, has_tailremote_native))]
    {
        unsafe extern "C" {
            fn cb_console_api(
                method: *const c_char,
                path: *const c_char,
                data: *const u8,
                size: usize,
                out: *mut u8,
                cap: usize,
                written: *mut usize,
            ) -> i32;
        }
        let method = CString::new(method).ok()?;
        let path = CString::new(path).ok()?;
        let mut output = vec![0u8; 512 * 1024];
        let mut written = 0;
        // SAFETY: synchronous with bounded buffers. The native console lives for
        // the process lifetime and is initialized before accepting any peers.
        let status = unsafe {
            cb_console_api(
                method.as_ptr(),
                path.as_ptr(),
                body.as_ptr(),
                body.len(),
                output.as_mut_ptr(),
                output.len(),
                &mut written,
            )
        };
        output.truncate(written);
        Some((status.try_into().ok()?, output))
    }
    #[cfg(not(all(windows, has_tailremote_native)))]
    {
        let _ = (method, path, body);
        None
    }
}
