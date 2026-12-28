//! Cross-platform native viewer OS clipboard bridge (text, HTML, PNG images, and file lists).
//!
//! Used by the viewer's own loopback desktop gateway so bidirectional copy/paste works
//! reliably inside Tauri WebViews and iframes, including images and Finder/Explorer files.
#[cfg(not(all(any(target_os = "macos", target_os = "windows"), has_tailremote_native)))]
use anyhow::bail;
use anyhow::{Result, ensure};
use std::path::{Path, PathBuf};

pub const MAX_TEXT_BYTES: usize = 2 * 1024 * 1024;
pub const MAX_IMAGE_BYTES: usize = 32 * 1024 * 1024;
pub const MAX_CLIPBOARD_FILES: usize = 64;

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum ClipboardContent {
    Empty,
    Text { text: String, html: Option<String> },
    Image { png: Vec<u8> },
    Files { paths: Vec<PathBuf> },
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ClipboardSnapshot {
    /// OS change counter (macOS/Windows) or content digest (Linux) to skip unchanged syncs.
    pub seq: String,
    pub content: ClipboardContent,
}

/// Whether this build/host supports native viewer OS clipboard access.
pub fn supported() -> bool {
    #[cfg(all(any(target_os = "macos", target_os = "windows"), has_tailremote_native))]
    {
        true
    }
    #[cfg(target_os = "linux")]
    {
        linux::backend().is_some()
    }
    #[cfg(not(any(
        all(any(target_os = "macos", target_os = "windows"), has_tailremote_native),
        target_os = "linux"
    )))]
    {
        false
    }
}

pub fn snapshot() -> Result<ClipboardSnapshot> {
    #[cfg(all(any(target_os = "macos", target_os = "windows"), has_tailremote_native))]
    {
        ffi::read()
    }
    #[cfg(target_os = "linux")]
    {
        linux::read()
    }
    #[cfg(not(any(
        all(any(target_os = "macos", target_os = "windows"), has_tailremote_native),
        target_os = "linux"
    )))]
    {
        bail!("Native clipboard bridge is unavailable in this build")
    }
}

pub fn write_text(text: &str, html: Option<&str>) -> Result<String> {
    ensure!(text.len() <= MAX_TEXT_BYTES, "Clipboard text exceeds 2 MiB");
    if let Some(html) = html {
        ensure!(html.len() <= MAX_TEXT_BYTES, "Clipboard HTML exceeds 2 MiB");
    }
    #[cfg(all(any(target_os = "macos", target_os = "windows"), has_tailremote_native))]
    {
        ffi::write_text(text, html)
    }
    #[cfg(target_os = "linux")]
    {
        linux::write_text(text, html)
    }
    #[cfg(not(any(
        all(any(target_os = "macos", target_os = "windows"), has_tailremote_native),
        target_os = "linux"
    )))]
    {
        let _ = (text, html);
        bail!("Native clipboard bridge is unavailable in this build")
    }
}

pub fn write_image_png(png: &[u8]) -> Result<String> {
    ensure!(
        !png.is_empty() && png.len() <= MAX_IMAGE_BYTES,
        "Invalid PNG image size"
    );
    #[cfg(all(any(target_os = "macos", target_os = "windows"), has_tailremote_native))]
    {
        ffi::write_image(png)
    }
    #[cfg(target_os = "linux")]
    {
        linux::write_image(png)
    }
    #[cfg(not(any(
        all(any(target_os = "macos", target_os = "windows"), has_tailremote_native),
        target_os = "linux"
    )))]
    {
        let _ = png;
        bail!("Native clipboard bridge is unavailable in this build")
    }
}

pub fn write_files(paths: &[PathBuf]) -> Result<String> {
    ensure!(
        !paths.is_empty() && paths.len() <= MAX_CLIPBOARD_FILES,
        "Invalid clipboard file list"
    );
    #[cfg(all(any(target_os = "macos", target_os = "windows"), has_tailremote_native))]
    {
        ffi::write_files(paths)
    }
    #[cfg(target_os = "linux")]
    {
        linux::write_files(paths)
    }
    #[cfg(not(any(
        all(any(target_os = "macos", target_os = "windows"), has_tailremote_native),
        target_os = "linux"
    )))]
    {
        let _ = paths;
        bail!("Native clipboard bridge is unavailable in this build")
    }
}

/// Sanitize an untrusted remote filename into a safe single path segment for staging.
pub fn sanitize_filename(raw: &str, fallback_index: usize) -> String {
    let base = Path::new(raw)
        .file_name()
        .and_then(|n| n.to_str())
        .unwrap_or_default();
    let cleaned: String = base
        .chars()
        .filter(|&c| {
            !c.is_control()
                && !matches!(c, '/' | '\\' | ':' | '*' | '?' | '"' | '<' | '>' | '|')
                && !matches!(c, '\u{202A}'..='\u{202E}' | '\u{2066}'..='\u{2069}' | '\u{200E}' | '\u{200F}')
        })
        .collect();
    let trimmed = cleaned.trim().trim_matches('.');
    if trimmed.is_empty() || trimmed == "." || trimmed == ".." {
        format!("file-{fallback_index}")
    } else if trimmed.len() > 200 {
        trimmed.chars().take(200).collect()
    } else {
        trimmed.to_owned()
    }
}

#[cfg(all(any(target_os = "macos", target_os = "windows"), has_tailremote_native))]
mod ffi {
    use super::*;

    unsafe extern "C" {
        fn cb_clipboard_free(ptr: *mut u8);
        fn cb_clipboard_read(
            out_kind: *mut i32,
            out_seq: *mut u64,
            out_data: *mut *mut u8,
            out_len: *mut usize,
            out_extra: *mut *mut u8,
            out_extra_len: *mut usize,
        ) -> i32;
        fn cb_clipboard_write_text(
            text_ptr: *const u8,
            text_len: usize,
            html_ptr: *const u8,
            html_len: usize,
            out_seq: *mut u64,
        ) -> i32;
        fn cb_clipboard_write_image(png_ptr: *const u8, png_len: usize, out_seq: *mut u64) -> i32;
        fn cb_clipboard_write_files(
            paths_ptr: *const u8,
            paths_len: usize,
            out_seq: *mut u64,
        ) -> i32;
    }

    struct ForeignBuf(*mut u8, usize);
    impl ForeignBuf {
        fn into_vec(self) -> Vec<u8> {
            if self.0.is_null() || self.1 == 0 {
                return Vec::new();
            }
            // SAFETY: `cb_clipboard_read` allocated `self.1` initialized bytes.
            unsafe { std::slice::from_raw_parts(self.0, self.1).to_vec() }
        }
    }
    impl Drop for ForeignBuf {
        fn drop(&mut self) {
            if !self.0.is_null() {
                // SAFETY: pointer came from `cb_clipboard_read`.
                unsafe { cb_clipboard_free(self.0) };
                self.0 = std::ptr::null_mut();
            }
        }
    }

    pub fn read() -> Result<ClipboardSnapshot> {
        let mut kind: i32 = 0;
        let mut seq: u64 = 0;
        let mut data_ptr: *mut u8 = std::ptr::null_mut();
        let mut data_len: usize = 0;
        let mut extra_ptr: *mut u8 = std::ptr::null_mut();
        let mut extra_len: usize = 0;
        // SAFETY: all output pointers are valid stack locals.
        let rc = unsafe {
            cb_clipboard_read(
                &mut kind,
                &mut seq,
                &mut data_ptr,
                &mut data_len,
                &mut extra_ptr,
                &mut extra_len,
            )
        };
        let data = ForeignBuf(data_ptr, data_len).into_vec();
        let extra = ForeignBuf(extra_ptr, extra_len).into_vec();
        ensure!(rc == 0, "Failed to read native clipboard");

        let content = match kind {
            1 => {
                let text = String::from_utf8(data).unwrap_or_default();
                let html = (!extra.is_empty())
                    .then(|| String::from_utf8(extra).ok())
                    .flatten()
                    .filter(|s| !s.is_empty());
                if text.is_empty() && html.is_none() {
                    ClipboardContent::Empty
                } else {
                    ClipboardContent::Text { text, html }
                }
            }
            2 if !data.is_empty() => ClipboardContent::Image { png: data },
            3 if !data.is_empty() => {
                let paths: Vec<PathBuf> = data
                    .split(|&b| b == 0)
                    .filter(|s| !s.is_empty())
                    .filter_map(|s| std::str::from_utf8(s).ok())
                    .map(PathBuf::from)
                    .take(MAX_CLIPBOARD_FILES)
                    .collect();
                if paths.is_empty() {
                    ClipboardContent::Empty
                } else {
                    ClipboardContent::Files { paths }
                }
            }
            _ => ClipboardContent::Empty,
        };
        Ok(ClipboardSnapshot {
            seq: format!("os:{seq}"),
            content,
        })
    }

    pub fn write_text(text: &str, html: Option<&str>) -> Result<String> {
        let mut seq: u64 = 0;
        let (hptr, hlen) = html.map_or((std::ptr::null(), 0), |h| (h.as_ptr(), h.len()));
        // SAFETY: valid UTF-8 byte slices live through the synchronous FFI call.
        let rc =
            unsafe { cb_clipboard_write_text(text.as_ptr(), text.len(), hptr, hlen, &mut seq) };
        ensure!(rc == 0, "Failed to write text to native clipboard");
        Ok(format!("os:{seq}"))
    }

    pub fn write_image(png: &[u8]) -> Result<String> {
        let mut seq: u64 = 0;
        // SAFETY: `png` slice is valid for `png.len()` bytes.
        let rc = unsafe { cb_clipboard_write_image(png.as_ptr(), png.len(), &mut seq) };
        ensure!(rc == 0, "Failed to write image to native clipboard");
        Ok(format!("os:{seq}"))
    }

    pub fn write_files(paths: &[PathBuf]) -> Result<String> {
        let mut joined = Vec::new();
        for p in paths {
            let s = p.to_string_lossy();
            if !s.is_empty() {
                joined.extend_from_slice(s.as_bytes());
                joined.push(0);
            }
        }
        ensure!(!joined.is_empty(), "No valid file paths to copy");
        let mut seq: u64 = 0;
        // SAFETY: `joined` slice is valid for `joined.len()` bytes.
        let rc = unsafe { cb_clipboard_write_files(joined.as_ptr(), joined.len(), &mut seq) };
        ensure!(rc == 0, "Failed to write files to native clipboard");
        Ok(format!("os:{seq}"))
    }
}

#[cfg(target_os = "linux")]
mod linux {
    use super::*;
    use std::io::Write;
    use std::process::{Command, Stdio};

    #[derive(Clone, Copy)]
    pub enum Backend {
        Wayland,
        X11,
    }

    fn has_bin(name: &str) -> bool {
        std::env::var_os("PATH")
            .is_some_and(|p| std::env::split_paths(&p).any(|dir| dir.join(name).is_file()))
    }

    pub fn backend() -> Option<Backend> {
        if std::env::var_os("WAYLAND_DISPLAY").is_some()
            && has_bin("wl-paste")
            && has_bin("wl-copy")
        {
            return Some(Backend::Wayland);
        }
        if std::env::var_os("DISPLAY").is_some() && has_bin("xclip") {
            return Some(Backend::X11);
        }
        None
    }

    fn run_out(program: &str, args: &[&str]) -> Option<Vec<u8>> {
        let out = Command::new(program)
            .args(args)
            .stdin(Stdio::null())
            .stderr(Stdio::null())
            .output()
            .ok()?;
        out.status.success().then_some(out.stdout)
    }

    fn run_in(program: &str, args: &[&str], input: &[u8]) -> Result<()> {
        let mut child = Command::new(program)
            .args(args)
            .stdin(Stdio::piped())
            .stdout(Stdio::null())
            .stderr(Stdio::null())
            .spawn()?;
        if let Some(mut stdin) = child.stdin.take() {
            stdin.write_all(input)?;
        }
        let status = child.wait()?;
        ensure!(status.success(), "{program} exited with {status}");
        Ok(())
    }

    fn digest(kind: &str, bytes: &[u8]) -> String {
        use std::hash::{Hash, Hasher};
        let mut h = std::collections::hash_map::DefaultHasher::new();
        kind.hash(&mut h);
        bytes.len().hash(&mut h);
        bytes[..bytes.len().min(4096)].hash(&mut h);
        if bytes.len() > 4096 {
            bytes[bytes.len() - 4096..].hash(&mut h);
        }
        format!("hash:{kind}:{}:{:016x}", bytes.len(), h.finish())
    }

    fn parse_uri_list(bytes: &[u8]) -> Vec<PathBuf> {
        let Ok(text) = std::str::from_utf8(bytes) else {
            return Vec::new();
        };
        text.lines()
            .filter_map(|line| {
                let raw = line.trim().strip_prefix("file://")?;
                let path = raw.strip_prefix("localhost").unwrap_or(raw);
                if !path.starts_with('/') {
                    return None;
                }
                let decoded = percent_decode(path)?;
                Some(PathBuf::from(decoded))
            })
            .take(MAX_CLIPBOARD_FILES)
            .collect()
    }

    fn percent_decode(input: &str) -> Option<String> {
        let mut out = Vec::with_capacity(input.len());
        let bytes = input.as_bytes();
        let mut i = 0;
        while i < bytes.len() {
            if bytes[i] == b'%' && i + 2 < bytes.len() {
                let hex = std::str::from_utf8(&bytes[i + 1..i + 3]).ok()?;
                out.push(u8::from_str_radix(hex, 16).ok()?);
                i += 3;
            } else {
                out.push(bytes[i]);
                i += 1;
            }
        }
        String::from_utf8(out).ok()
    }

    fn encode_uri_list(paths: &[PathBuf]) -> String {
        let mut out = String::new();
        for path in paths {
            let s = path.to_string_lossy();
            out.push_str("file://");
            for b in s.as_bytes() {
                if b.is_ascii_alphanumeric() || matches!(b, b'/' | b'-' | b'_' | b'.' | b'~') {
                    out.push(*b as char);
                } else {
                    out.push_str(&format!("%{b:02X}"));
                }
            }
            out.push_str("\r\n");
        }
        out
    }

    pub fn read() -> Result<ClipboardSnapshot> {
        let Some(be) = backend() else {
            bail!("No Linux clipboard utility (wl-paste/xclip) found");
        };
        let types_bytes = match be {
            Backend::Wayland => run_out("wl-paste", &["--list-types"]),
            Backend::X11 => run_out("xclip", &["-selection", "clipboard", "-t", "TARGETS", "-o"]),
        };
        let types = types_bytes
            .as_deref()
            .and_then(|b| std::str::from_utf8(b).ok())
            .unwrap_or_default();
        if types
            .lines()
            .any(|l| l.trim() == "x-kde-passwordManagerHint")
        {
            return Ok(ClipboardSnapshot {
                seq: "empty".into(),
                content: ClipboardContent::Empty,
            });
        }
        let has = |mime: &str| types.lines().any(|l| l.trim() == mime);
        let read_mime = |mime: &str| match be {
            Backend::Wayland => run_out("wl-paste", &["--type", mime]),
            Backend::X11 => run_out("xclip", &["-selection", "clipboard", "-t", mime, "-o"]),
        };

        if has("text/uri-list")
            && let Some(data) = read_mime("text/uri-list")
        {
            let paths = parse_uri_list(&data);
            if !paths.is_empty() {
                return Ok(ClipboardSnapshot {
                    seq: digest("files", &data),
                    content: ClipboardContent::Files { paths },
                });
            }
        }
        if has("image/png")
            && let Some(png) = read_mime("image/png")
            && !png.is_empty()
            && png.len() <= MAX_IMAGE_BYTES
        {
            let seq = digest("image", &png);
            return Ok(ClipboardSnapshot {
                seq,
                content: ClipboardContent::Image { png },
            });
        }
        for mime in ["text/plain;charset=utf-8", "UTF8_STRING", "text/plain"] {
            if has(mime)
                && let Some(bytes) = match be {
                    Backend::Wayland => run_out("wl-paste", &["--no-newline", "--type", mime]),
                    Backend::X11 => {
                        run_out("xclip", &["-selection", "clipboard", "-t", mime, "-o"])
                    }
                }
                && bytes.len() <= MAX_TEXT_BYTES
                && let Ok(text) = String::from_utf8(bytes)
                && !text.is_empty()
            {
                let seq = digest("text", text.as_bytes());
                return Ok(ClipboardSnapshot {
                    seq,
                    content: ClipboardContent::Text { text, html: None },
                });
            }
        }
        Ok(ClipboardSnapshot {
            seq: "empty".into(),
            content: ClipboardContent::Empty,
        })
    }

    pub fn write_text(text: &str, _html: Option<&str>) -> Result<String> {
        let Some(be) = backend() else {
            bail!("No Linux clipboard utility found");
        };
        match be {
            Backend::Wayland => run_in(
                "wl-copy",
                &["--type", "text/plain;charset=utf-8"],
                text.as_bytes(),
            )?,
            Backend::X11 => run_in("xclip", &["-selection", "clipboard", "-i"], text.as_bytes())?,
        }
        Ok(digest("text", text.as_bytes()))
    }

    pub fn write_image(png: &[u8]) -> Result<String> {
        let Some(be) = backend() else {
            bail!("No Linux clipboard utility found");
        };
        match be {
            Backend::Wayland => run_in("wl-copy", &["--type", "image/png"], png)?,
            Backend::X11 => run_in(
                "xclip",
                &["-selection", "clipboard", "-t", "image/png", "-i"],
                png,
            )?,
        }
        Ok(digest("image", png))
    }

    pub fn write_files(paths: &[PathBuf]) -> Result<String> {
        let Some(be) = backend() else {
            bail!("No Linux clipboard utility found");
        };
        let uri_list = encode_uri_list(paths);
        match be {
            Backend::Wayland => {
                run_in("wl-copy", &["--type", "text/uri-list"], uri_list.as_bytes())?
            }
            Backend::X11 => run_in(
                "xclip",
                &["-selection", "clipboard", "-t", "text/uri-list", "-i"],
                uri_list.as_bytes(),
            )?,
        }
        Ok(digest("files", uri_list.as_bytes()))
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn sanitize_filename_strips_traversal_controls_and_bidi() {
        assert_eq!(sanitize_filename("../../etc/passwd", 1), "passwd");
        assert_eq!(sanitize_filename("report:2026?.pdf", 1), "report2026.pdf");
        assert_eq!(sanitize_filename("..", 2), "file-2");
        assert_eq!(sanitize_filename("\u{202E}gpj.exe", 3), "gpj.exe");
    }
}
