//! Owner notification for the tray: messages waiting in the inbound approval queue.
//! Reads the existing mailbox count; approving still happens in the Web UI or CLI.
use crate::i18n::Locale;
use std::path::PathBuf;

/// Pending access approvals waiting for the owner, or 0 when unavailable.
pub async fn held(path: PathBuf) -> u64 {
    cranibox_node::access::Store::new(&path)
        .view()
        .map(|view| view.pending.len() as u64)
        .unwrap_or(0)
}

/// Tray tooltip for the node status and the approval queue.
pub fn tooltip(locale: Locale, status: &str, held: u64) -> String {
    match (locale, held) {
        (_, 0) => format!("Cranibox — {status}"),
        (Locale::Zh, n) => format!("Cranibox — {status} · {n} 条消息待批准"),
        (Locale::En, n) => format!("Cranibox — {status} · {n} awaiting approval"),
    }
}

/// Tray menu entry for the approval queue. Linux tray hosts do not show tooltips
/// (appindicator), so the count must also appear in the menu and the icon title.
pub fn menu_label(locale: Locale, held: u64) -> String {
    match (locale, held) {
        (Locale::Zh, 0) => "设备消息：没有待批准".to_owned(),
        (Locale::En, 0) => "Device messages: none awaiting approval".to_owned(),
        (Locale::Zh, n) => format!("{n} 条消息待批准，打开审批"),
        (Locale::En, n) => format!("{n} awaiting approval — review"),
    }
}

/// Text next to the tray icon where the host supports it (Linux appindicator).
pub fn title(locale: Locale, held: u64) -> Option<String> {
    (held > 0).then(|| match locale {
        Locale::Zh => format!("{held} 待批准"),
        Locale::En => format!("{held} pending"),
    })
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn tray_strings_match_single_locale_without_bilingual_slashes() {
        assert_eq!(tooltip(Locale::Zh, "本机服务运行中", 0), "Cranibox — 本机服务运行中");
        assert_eq!(
            tooltip(Locale::Zh, "本机服务运行中", 2),
            "Cranibox — 本机服务运行中 · 2 条消息待批准"
        );
        assert_eq!(
            tooltip(Locale::En, "Running", 2),
            "Cranibox — Running · 2 awaiting approval"
        );
        assert!(!menu_label(Locale::Zh, 0).contains('/'));
        assert!(!menu_label(Locale::En, 0).contains('/'));
        assert_eq!(menu_label(Locale::Zh, 3), "3 条消息待批准，打开审批");
        assert_eq!(menu_label(Locale::En, 3), "3 awaiting approval — review");
        assert_eq!(title(Locale::Zh, 0), None);
        assert_eq!(title(Locale::Zh, 2).as_deref(), Some("2 待批准"));
        assert_eq!(title(Locale::En, 2).as_deref(), Some("2 pending"));
    }
}
