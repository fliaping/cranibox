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
