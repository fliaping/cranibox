//! Embedded TailRemote browser viewer assets, materialized once into a private cache
//! directory so the single Cranibox binary needs no external Web folder on disk.
use anyhow::{Context, Result};
use std::path::{Path, PathBuf};

const FILES: &[(&str, &[u8])] = &[
    ("api.js", include_bytes!("../vendor/tailremote/web/api.js")),
    ("app.js", include_bytes!("../vendor/tailremote/web/app.js")),
    (
        "clipboard-data.js",
        include_bytes!("../vendor/tailremote/web/clipboard-data.js"),
    ),
    (
        "codec.js",
        include_bytes!("../vendor/tailremote/web/codec.js"),
    ),
    (
        "cranibox-host-cursor.js",
        include_bytes!("../vendor/tailremote/web/cranibox-host-cursor.js"),
    ),
    (
        "cranibox-windows.js",
        include_bytes!("../vendor/tailremote/web/cranibox-windows.js"),
    ),
    (
        "display-mode.js",
        include_bytes!("../vendor/tailremote/web/display-mode.js"),
    ),
    (
        "display-switcher.js",
        include_bytes!("../vendor/tailremote/web/display-switcher.js"),
    ),
    (
        "i18n.js",
        include_bytes!("../vendor/tailremote/web/i18n.js"),
    ),
    (
        "i18n/de.json",
        include_bytes!("../vendor/tailremote/web/i18n/de.json"),
    ),
    (
        "i18n/es.json",
        include_bytes!("../vendor/tailremote/web/i18n/es.json"),
    ),
    (
        "i18n/fr.json",
        include_bytes!("../vendor/tailremote/web/i18n/fr.json"),
    ),
    (
        "i18n/ja.json",
        include_bytes!("../vendor/tailremote/web/i18n/ja.json"),
    ),
    (
        "i18n/ko.json",
        include_bytes!("../vendor/tailremote/web/i18n/ko.json"),
    ),
    (
        "i18n/pt.json",
        include_bytes!("../vendor/tailremote/web/i18n/pt.json"),
    ),
    (
        "i18n/zh-Hans.json",
        include_bytes!("../vendor/tailremote/web/i18n/zh-Hans.json"),
    ),
    (
        "i18n/zh-Hant.json",
        include_bytes!("../vendor/tailremote/web/i18n/zh-Hant.json"),
    ),
    (
        "icon-180.png",
        include_bytes!("../vendor/tailremote/web/icon-180.png"),
    ),
    (
        "icon.svg",
        include_bytes!("../vendor/tailremote/web/icon.svg"),
    ),
    (
        "index.html",
        include_bytes!("../vendor/tailremote/web/index.html"),
    ),
    (
        "input-sender.js",
        include_bytes!("../vendor/tailremote/web/input-sender.js"),
    ),
    (
        "input-soft-keyboard.js",
        include_bytes!("../vendor/tailremote/web/input-soft-keyboard.js"),
    ),
    (
        "input-touch.js",
        include_bytes!("../vendor/tailremote/web/input-touch.js"),
    ),
    (
        "input.js",
        include_bytes!("../vendor/tailremote/web/input.js"),
    ),
    (
        "mobile-ui.js",
        include_bytes!("../vendor/tailremote/web/mobile-ui.js"),
    ),
    (
        "overlay.js",
        include_bytes!("../vendor/tailremote/web/overlay.js"),
    ),
    (
        "panel-stream.js",
        include_bytes!("../vendor/tailremote/web/panel-stream.js"),
    ),
    (
        "panels.js",
        include_bytes!("../vendor/tailremote/web/panels.js"),
    ),
    (
        "presentation-watchdog.js",
        include_bytes!("../vendor/tailremote/web/presentation-watchdog.js"),
    ),
    (
        "rtc-stats.js",
        include_bytes!("../vendor/tailremote/web/rtc-stats.js"),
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
    (
        "zoom.js",
        include_bytes!("../vendor/tailremote/web/zoom.js"),
    ),
];

pub fn materialize(base_dir: &Path) -> Result<PathBuf> {
    let dir = base_dir.join("tailremote-web");
    std::fs::create_dir_all(&dir)
        .with_context(|| format!("create TailRemote web asset directory {}", dir.display()))?;
    for (name, bytes) in FILES {
        let dest = dir.join(name);
        if let Some(parent) = dest.parent() {
            std::fs::create_dir_all(parent).with_context(|| {
                format!("create TailRemote web asset directory {}", parent.display())
            })?;
        }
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
