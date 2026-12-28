//! Native viewer-side clipboard bridge for local loopback desktop gateways.
//!
//! Runs inside the viewer's own `cranibox-node` process and talks to the remote
//! TailRemote host over the already-authenticated `desktop_page::Page` tunnel,
//! bypassing browser/WKWebView clipboard restrictions for text, images, and files.
use super::desktop_page::Page;
use anyhow::{Context, Result, bail, ensure};
use axum::{
    Json,
    body::Body,
    http::{HeaderMap, HeaderValue, Request, StatusCode},
    response::{IntoResponse, Response},
};
use cranibox_desktop::clipboard::{self, ClipboardContent};
use futures_util::StreamExt;
use serde::Deserialize;
use serde_json::{Value, json};
use std::{
    collections::BTreeSet,
    path::{Path, PathBuf},
    time::{Duration, SystemTime, UNIX_EPOCH},
};
use tokio::io::AsyncWriteExt;
use tokio_util::sync::CancellationToken;
use uuid::Uuid;

const AUTO_PULL_MAX_BYTES: u64 = 200 * 1024 * 1024;
const MANUAL_PULL_MAX_BYTES: u64 = 1024 * 1024 * 1024;
const PUSH_FILES_MAX_COUNT: usize = 64;
const PUSH_FILES_MAX_BYTES: u64 = 512 * 1024 * 1024;
const STAGE_TTL: Duration = Duration::from_secs(24 * 3600);

#[derive(Default)]
pub(crate) struct BridgeState {
    pub last_seq: Option<String>,
}

pub(crate) async fn handle(
    page: &Page,
    request: Request<Body>,
    subpath: &str,
    cancel: CancellationToken,
) -> Result<Response> {
    let method = request.method().as_str();
    if method == "GET" && subpath == "capabilities" {
        return Ok(Json(json!({
            "native": page.native_clipboard_enabled(),
            "autoFileMaxBytes": AUTO_PULL_MAX_BYTES,
        }))
        .into_response());
    }
    if !page.native_clipboard_enabled() {
        return Ok((StatusCode::NOT_FOUND, "Native clipboard bridge unavailable").into_response());
    }
    if method != "POST" {
        return Ok((StatusCode::METHOD_NOT_ALLOWED, "POST required").into_response());
    }
    let bytes = axum::body::to_bytes(request.into_body(), 4 * 1024 * 1024)
        .await
        .context("Read clipboard bridge request")?;
    let body: Value = if bytes.is_empty() {
        json!({})
    } else {
        serde_json::from_slice(&bytes).context("Invalid clipboard bridge JSON")?
    };

    let result = match subpath {
        "write" => handle_write(page, body, cancel).await,
        "pull-image" => handle_pull_image(page, body, cancel).await,
        "pull-files" => handle_pull_files(page, body, cancel).await,
        "push" => handle_push(page, body, cancel).await,
        _ => return Ok((StatusCode::NOT_FOUND, "Unknown clipboard operation").into_response()),
    };
    match result {
        Ok(value) => Ok(Json(value).into_response()),
        Err(error) => Ok((
            StatusCode::BAD_REQUEST,
            Json(json!({ "error": format!("{error:#}") })),
        )
            .into_response()),
    }
}

fn valid_token(token: &str) -> bool {
    !token.is_empty()
        && token.len() <= 128
        && token
            .bytes()
            .all(|b| b.is_ascii_alphanumeric() || b == b'-' || b == b'_')
}

fn percent_encode_header(input: &str) -> String {
    let mut out = String::with_capacity(input.len());
    for b in input.as_bytes() {
        if b.is_ascii_alphanumeric() || matches!(b, b'-' | b'_' | b'.' | b'~') {
            out.push(*b as char);
        } else {
            out.push_str(&format!("%{b:02X}"));
        }
    }
    out
}

async fn handle_write(page: &Page, body: Value, cancel: CancellationToken) -> Result<Value> {
    #[derive(Deserialize)]
    struct WriteReq {
        #[serde(default)]
        text: Option<String>,
        #[serde(default)]
        html: Option<String>,
        #[serde(default, rename = "fetchText")]
        fetch_text: bool,
    }
    let req: WriteReq = serde_json::from_value(body)?;
    let (text, html) = if req.fetch_text {
        let remote = page
            .remote_json("GET", "/api/clipboard", None, cancel)
            .await?;
        let fetched = remote["text"].as_str().unwrap_or_default().to_owned();
        (fetched, None)
    } else {
        (req.text.unwrap_or_default(), req.html)
    };
    ensure!(
        !text.is_empty() || html.as_deref().is_some_and(|h| !h.is_empty()),
        "Clipboard text is empty"
    );
    let seq = tokio::task::spawn_blocking(move || clipboard::write_text(&text, html.as_deref()))
        .await??;
    page.set_clipboard_seq(seq.clone()).await;
    Ok(json!({ "ok": true, "seq": seq }))
}

async fn handle_pull_image(page: &Page, body: Value, cancel: CancellationToken) -> Result<Value> {
    #[derive(Deserialize)]
    struct PullImageReq {
        token: String,
    }
    let req: PullImageReq = serde_json::from_value(body)?;
    ensure!(valid_token(&req.token), "Invalid download token");
    let path = format!("/api/files/download?token={}", req.token);
    let png = page
        .remote_bytes(&path, clipboard::MAX_IMAGE_BYTES, cancel)
        .await?;
    ensure!(!png.is_empty(), "Downloaded clipboard image is empty");
    let len = png.len();
    let seq = tokio::task::spawn_blocking(move || clipboard::write_image_png(&png)).await??;
    page.set_clipboard_seq(seq.clone()).await;
    Ok(json!({ "ok": true, "seq": seq, "bytes": len }))
}

async fn handle_pull_files(page: &Page, body: Value, cancel: CancellationToken) -> Result<Value> {
    #[derive(Deserialize)]
    struct RemoteFile {
        token: String,
        name: String,
        #[serde(default)]
        size: u64,
    }
    #[derive(Deserialize)]
    struct PullFilesReq {
        files: Vec<RemoteFile>,
        #[serde(default)]
        manual: bool,
    }
    let req: PullFilesReq = serde_json::from_value(body)?;
    ensure!(
        !req.files.is_empty() && req.files.len() <= 32,
        "Invalid remote file list"
    );
    let cap = if req.manual {
        MANUAL_PULL_MAX_BYTES
    } else {
        AUTO_PULL_MAX_BYTES
    };
    let declared_total: u64 = req
        .files
        .iter()
        .fold(0u64, |acc, f| acc.saturating_add(f.size));
    ensure!(
        declared_total <= cap,
        "Files exceed clipboard sync size limit"
    );

    let root = std::env::temp_dir().join("cranibox-clipboard");
    let _ = tokio::task::spawn_blocking({
        let root = root.clone();
        move || prune_old_staging(&root)
    })
    .await;
    let stage_dir = root.join(Uuid::new_v4().simple().to_string());
    tokio::fs::create_dir_all(&stage_dir)
        .await
        .context("Create clipboard staging directory")?;
    #[cfg(unix)]
    {
        use std::os::unix::fs::PermissionsExt;
        let _ = std::fs::set_permissions(&root, std::fs::Permissions::from_mode(0o700));
        let _ = std::fs::set_permissions(&stage_dir, std::fs::Permissions::from_mode(0o700));
    }

    let mut staged_paths = Vec::with_capacity(req.files.len());
    let mut used_names = BTreeSet::new();
    let mut total_written: u64 = 0;

    for (idx, file) in req.files.iter().enumerate() {
        ensure!(valid_token(&file.token), "Invalid download token");
        let base = clipboard::sanitize_filename(&file.name, idx + 1);
        let unique = unique_name(&base, &mut used_names);
        let dest = stage_dir.join(&unique);
        let remote_path = format!("/api/files/download?token={}", file.token);
        let written = stream_download_to_file(
            page,
            &remote_path,
            &dest,
            cap.saturating_sub(total_written),
            cancel.clone(),
        )
        .await?;
        total_written = total_written.saturating_add(written);
        staged_paths.push(dest);
    }

    let count = staged_paths.len();
    let seq = tokio::task::spawn_blocking(move || clipboard::write_files(&staged_paths)).await??;
    page.set_clipboard_seq(seq.clone()).await;
    Ok(json!({ "ok": true, "seq": seq, "count": count, "bytes": total_written }))
}

async fn handle_push(page: &Page, body: Value, cancel: CancellationToken) -> Result<Value> {
    #[derive(Deserialize, Default)]
    struct PushReq {
        #[serde(default)]
        force: bool,
        #[serde(default = "default_true", rename = "allowFiles")]
        allow_files: bool,
    }
    fn default_true() -> bool {
        true
    }
    let req: PushReq = serde_json::from_value(body).unwrap_or_default();

    let snap = tokio::task::spawn_blocking(clipboard::snapshot).await??;
    if !req.force && page.clipboard_seq().await.as_deref() == Some(snap.seq.as_str()) {
        return Ok(json!({ "ok": true, "skipped": true, "seq": snap.seq }));
    }

    match snap.content {
        ClipboardContent::Empty => Ok(json!({ "ok": true, "skipped": true, "kind": "empty" })),
        ClipboardContent::Text { text, html } => {
            let payload = match html {
                Some(html) if !html.is_empty() => json!({ "html": html, "text": text }),
                _ => json!({ "text": text }),
            };
            page.remote_json("POST", "/api/clipboard", Some(payload), cancel)
                .await?;
            page.set_clipboard_seq(snap.seq.clone()).await;
            Ok(json!({ "ok": true, "kind": "text", "seq": snap.seq }))
        }
        ClipboardContent::Image { png } => {
            let ts = SystemTime::now()
                .duration_since(UNIX_EPOCH)
                .unwrap_or_default()
                .as_millis();
            let filename = format!("clipboard-{ts}.png");
            let transfer_id = format!("cb-{}", Uuid::new_v4().simple());
            let mut headers = HeaderMap::new();
            headers.insert("x-filename", HeaderValue::from_str(&filename)?);
            headers.insert("x-destination", HeaderValue::from_static("clipboard"));
            headers.insert("x-transfer-id", HeaderValue::from_str(&transfer_id)?);
            let uploaded = page
                .remote_upload(headers, Body::from(png), cancel.clone())
                .await?;
            let stored = uploaded["path"].as_str().unwrap_or(&filename).to_owned();
            page.remote_json(
                "POST",
                "/api/clipboard",
                Some(json!({ "files": [stored] })),
                cancel,
            )
            .await?;
            page.set_clipboard_seq(snap.seq.clone()).await;
            Ok(json!({ "ok": true, "kind": "image", "seq": snap.seq }))
        }
        ClipboardContent::Files { paths } => {
            if !req.allow_files {
                return Ok(json!({ "ok": true, "skipped": true, "kind": "files" }));
            }
            let plan = tokio::task::spawn_blocking(move || collect_local_entries(&paths)).await??;
            if plan.entries.is_empty() {
                return Ok(json!({ "ok": true, "skipped": true, "kind": "empty" }));
            }
            let transfer_id = format!("cb-{}", Uuid::new_v4().simple());
            let mut clipboard_paths = BTreeSet::new();
            for entry in plan.entries {
                let mut headers = HeaderMap::new();
                headers.insert(
                    "x-filename",
                    HeaderValue::from_str(&percent_encode_header(&entry.name))?,
                );
                headers.insert("x-destination", HeaderValue::from_static("clipboard"));
                headers.insert("x-transfer-id", HeaderValue::from_str(&transfer_id)?);
                if entry.is_dir {
                    headers.insert("x-entry-type", HeaderValue::from_static("directory"));
                }
                if let Some(rel) = &entry.rel_path {
                    headers.insert(
                        "x-relative-path",
                        HeaderValue::from_str(&percent_encode_header(rel))?,
                    );
                }
                let upload_body = if entry.is_dir {
                    Body::empty()
                } else {
                    let bytes = tokio::fs::read(&entry.disk_path)
                        .await
                        .with_context(|| format!("Read {}", entry.name))?;
                    Body::from(bytes)
                };
                let uploaded = page
                    .remote_upload(headers, upload_body, cancel.clone())
                    .await?;
                if let Some(top_dir) = entry.top_dir {
                    clipboard_paths.insert(format!("{transfer_id}/{top_dir}"));
                } else if let Some(stored) = uploaded["path"].as_str() {
                    clipboard_paths.insert(stored.to_owned());
                }
            }
            ensure!(!clipboard_paths.is_empty(), "No clipboard files uploaded");
            let file_list: Vec<String> = clipboard_paths.into_iter().collect();
            let count = file_list.len();
            page.remote_json(
                "POST",
                "/api/clipboard",
                Some(json!({ "files": file_list })),
                cancel,
            )
            .await?;
            page.set_clipboard_seq(snap.seq.clone()).await;
            Ok(json!({ "ok": true, "kind": "files", "count": count, "seq": snap.seq }))
        }
    }
}

struct UploadEntry {
    disk_path: PathBuf,
    name: String,
    rel_path: Option<String>,
    top_dir: Option<String>,
    is_dir: bool,
}

struct UploadPlan {
    entries: Vec<UploadEntry>,
}

fn collect_local_entries(roots: &[PathBuf]) -> Result<UploadPlan> {
    let mut entries = Vec::new();
    let mut total_bytes: u64 = 0;

    fn walk(
        path: &Path,
        top_dir: &str,
        rel_prefix: &str,
        entries: &mut Vec<UploadEntry>,
        total_bytes: &mut u64,
        depth: usize,
    ) -> Result<()> {
        ensure!(depth <= 16, "Folder nesting exceeds clipboard limit");
        let meta = std::fs::symlink_metadata(path)?;
        if meta.file_type().is_symlink() {
            return Ok(());
        }
        let name = path
            .file_name()
            .and_then(|n| n.to_str())
            .unwrap_or("file")
            .to_owned();
        let rel = if rel_prefix.is_empty() {
            name.clone()
        } else {
            format!("{rel_prefix}/{name}")
        };
        if meta.is_file() {
            ensure!(
                entries.len() < PUSH_FILES_MAX_COUNT,
                "Too many files in clipboard (max 64)"
            );
            *total_bytes = total_bytes.saturating_add(meta.len());
            ensure!(
                *total_bytes <= PUSH_FILES_MAX_BYTES,
                "Clipboard files exceed 512 MiB limit"
            );
            entries.push(UploadEntry {
                disk_path: path.to_path_buf(),
                name,
                rel_path: Some(rel),
                top_dir: Some(top_dir.to_owned()),
                is_dir: false,
            });
        } else if meta.is_dir() {
            let mut children = Vec::new();
            for item in std::fs::read_dir(path)?.flatten() {
                children.push(item.path());
            }
            if children.is_empty() {
                ensure!(
                    entries.len() < PUSH_FILES_MAX_COUNT,
                    "Too many entries in clipboard (max 64)"
                );
                entries.push(UploadEntry {
                    disk_path: path.to_path_buf(),
                    name,
                    rel_path: Some(rel),
                    top_dir: Some(top_dir.to_owned()),
                    is_dir: true,
                });
            } else {
                for child in children {
                    walk(&child, top_dir, &rel, entries, total_bytes, depth + 1)?;
                }
            }
        }
        Ok(())
    }

    for root in roots {
        let Ok(meta) = std::fs::symlink_metadata(root) else {
            continue;
        };
        if meta.file_type().is_symlink() {
            continue;
        }
        let Some(name) = root.file_name().and_then(|n| n.to_str()) else {
            continue;
        };
        if meta.is_file() {
            ensure!(
                entries.len() < PUSH_FILES_MAX_COUNT,
                "Too many files in clipboard (max 64)"
            );
            total_bytes = total_bytes.saturating_add(meta.len());
            ensure!(
                total_bytes <= PUSH_FILES_MAX_BYTES,
                "Clipboard files exceed 512 MiB limit"
            );
            entries.push(UploadEntry {
                disk_path: root.clone(),
                name: name.to_owned(),
                rel_path: None,
                top_dir: None,
                is_dir: false,
            });
        } else if meta.is_dir() {
            walk(root, name, "", &mut entries, &mut total_bytes, 0)?;
        }
    }

    Ok(UploadPlan { entries })
}

async fn stream_download_to_file(
    page: &Page,
    remote_path: &str,
    dest: &Path,
    max_bytes: u64,
    cancel: CancellationToken,
) -> Result<u64> {
    let mut stream = page.remote_download_stream(remote_path, cancel).await?;
    let mut file = tokio::fs::File::create(dest).await?;
    let mut written: u64 = 0;
    while let Some(chunk) = stream.next().await {
        let chunk = chunk.context("Read remote clipboard file stream")?;
        written = written.saturating_add(chunk.len() as u64);
        if written > max_bytes {
            drop(file);
            let _ = tokio::fs::remove_file(dest).await;
            bail!("Remote clipboard file exceeds size limit");
        }
        file.write_all(&chunk).await?;
    }
    file.flush().await?;
    Ok(written)
}

fn unique_name(base: &str, used: &mut BTreeSet<String>) -> String {
    if used.insert(base.to_ascii_lowercase()) {
        return base.to_owned();
    }
    let path = Path::new(base);
    let stem = path.file_stem().and_then(|s| s.to_str()).unwrap_or(base);
    let ext = path.extension().and_then(|s| s.to_str());
    for i in 1..1000 {
        let candidate = match ext {
            Some(ext) => format!("{stem} ({i}).{ext}"),
            None => format!("{stem} ({i})"),
        };
        if used.insert(candidate.to_ascii_lowercase()) {
            return candidate;
        }
    }
    format!("{}-{base}", Uuid::new_v4().simple())
}

fn prune_old_staging(root: &Path) {
    let Ok(entries) = std::fs::read_dir(root) else {
        return;
    };
    let cutoff = SystemTime::now()
        .checked_sub(STAGE_TTL)
        .unwrap_or(UNIX_EPOCH);
    for entry in entries.flatten() {
        let modified = entry
            .metadata()
            .and_then(|m| m.modified())
            .unwrap_or(UNIX_EPOCH);
        if modified < cutoff {
            let _ = std::fs::remove_dir_all(entry.path());
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn unique_name_disambiguates_case_insensitively() {
        let mut used = BTreeSet::new();
        assert_eq!(unique_name("photo.png", &mut used), "photo.png");
        assert_eq!(unique_name("Photo.png", &mut used), "Photo (1).png");
        assert_eq!(unique_name("photo.png", &mut used), "photo (2).png");
    }

    #[test]
    fn header_percent_encoding_preserves_utf8_names() {
        assert_eq!(percent_encode_header("report-1.pdf"), "report-1.pdf");
        assert_eq!(
            percent_encode_header("报告 1.png"),
            "%E6%8A%A5%E5%91%8A%201.png"
        );
    }
}
