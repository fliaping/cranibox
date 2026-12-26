//! Embedded TailRemote browser viewer assets, materialized once into a private cache
//! directory so the single Cranibox binary needs no external Web folder on disk.
use anyhow::{Context, Result};
use std::path::{Path, PathBuf};

const FILES: &[(&str, &[u8])] = &[
    ("api.js", include_bytes!("../vendor/tailremote/web/api.js")),
    ("app.js", include_bytes!("../vendor/tailremote/web/app.js")),
    ("codec.js", include_bytes!("../vendor/tailremote/web/codec.js")),
    (
        "display-mode.js",
        include_bytes!("../vendor/tailremote/web/display-mode.js"),
    ),
    ("i18n.js", include_bytes!("../vendor/tailremote/web/i18n.js")),
    (
        "icon-180.png",
        include_bytes!("../vendor/tailremote/web/icon-180.png"),
    ),
    ("icon.svg", include_bytes!("../vendor/tailremote/web/icon.svg")),
    (
        "index.html",
        include_bytes!("../vendor/tailremote/web/index.html"),
    ),
    (
        "input-sender.js",
        include_bytes!("../vendor/tailremote/web/input-sender.js"),
    ),
    (
        "input-touch.js",
        include_bytes!("../vendor/tailremote/web/input-touch.js"),
    ),
    ("input.js", include_bytes!("../vendor/tailremote/web/input.js")),
    (
        "mobile-ui.js",
        include_bytes!("../vendor/tailremote/web/mobile-ui.js"),
    ),
    (
        "overlay.js",
        include_bytes!("../vendor/tailremote/web/overlay.js"),
    ),
    (
        "panels.js",
        include_bytes!("../vendor/tailremote/web/panels.js"),
    ),
    (
        "session.js",
        include_bytes!("../vendor/tailremote/web/session.js"),
    ),
    (
        "style.css",
        include_bytes!("../vendor/tailremote/web/style.css"),
    ),
    (
        "transfer-clipboard.js",
        include_bytes!("../vendor/tailremote/web/transfer-clipboard.js"),
    ),
    (
        "transfer-queue.js",
        include_bytes!("../vendor/tailremote/web/transfer-queue.js"),
    ),
    (
        "transfer.js",
        include_bytes!("../vendor/tailremote/web/transfer.js"),
    ),
    (
        "viewer.webmanifest",
        include_bytes!("../vendor/tailremote/web/viewer.webmanifest"),
    ),
    ("zoom.js", include_bytes!("../vendor/tailremote/web/zoom.js")),
];

pub fn materialize(base_dir: &Path) -> Result<PathBuf> {
    let dir = base_dir.join("tailremote-web");
    std::fs::create_dir_all(&dir)
        .with_context(|| format!("create TailRemote web asset directory {}", dir.display()))?;
    for (name, bytes) in FILES {
        let dest = dir.join(name);
        let unchanged = std::fs::read(&dest)
            .ok()
            .is_some_and(|existing| existing == *bytes);
        if !unchanged {
            std::fs::write(&dest, bytes)
                .with_context(|| format!("write TailRemote asset {}", dest.display()))?;
        }
    }
    Ok(dir)
}
