//! Locale resolution for native tray menus, dialogs, and notifications.
//! Follows saved CraniBox preference (`zh-cn` or `en`), or the OS language when unset.
use std::path::Path;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Locale {
    Zh,
    En,
}

impl Locale {
    pub fn from_tag(tag: &str) -> Option<Self> {
        let lower = tag.trim().to_ascii_lowercase();
        if lower.is_empty() || lower == "system" || lower == "auto" {
            return None;
        }
        if lower.starts_with("zh") {
            Some(Self::Zh)
        } else if lower.starts_with("en") {
            Some(Self::En)
        } else {
            None
        }
    }

    pub fn code(self) -> &'static str {
        match self {
            Self::Zh => "zh-cn",
            Self::En => "en",
        }
    }

    pub fn text<'a>(self, zh: &'a str, en: &'a str) -> &'a str {
        match self {
            Self::Zh => zh,
            Self::En => en,
        }
    }
}

/// Detect the operating system's UI language (Chinese -> `Zh`, otherwise `En`).
pub fn detect_system_locale() -> Locale {
    #[cfg(target_os = "windows")]
    {
        // SAFETY: Win32 query with no pointer arguments.
        let lang_id = unsafe { windows_sys::Win32::Globalization::GetUserDefaultUILanguage() };
        // Primary language ID 0x04 is LANG_CHINESE.
        if (lang_id & 0x03ff) == 0x04 {
            return Locale::Zh;
        }
        return Locale::En;
    }

    #[cfg(not(target_os = "windows"))]
    {
        #[cfg(target_os = "macos")]
        {
            if let Ok(output) = std::process::Command::new("/usr/bin/defaults")
                .args(["read", "-g", "AppleLanguages"])
                .stdin(std::process::Stdio::null())
                .stderr(std::process::Stdio::null())
                .output()
                && output.status.success()
                && let Some(locale) =
                    parse_macos_apple_languages(&String::from_utf8_lossy(&output.stdout))
            {
                return locale;
            }
        }

        for key in ["LC_ALL", "LC_MESSAGES", "LANGUAGE", "LANG"] {
            if let Ok(value) = std::env::var(key)
                && let Some(locale) = parse_posix_locale(&value)
            {
                return locale;
            }
        }

        Locale::En
    }
}

/// Resolve the active native UI locale: saved user preference wins over system locale.
pub fn resolve(peers: &Path) -> Locale {
    let prefs = cranibox_node::app::preferences::read(peers);
    prefs
        .language
        .as_deref()
        .and_then(Locale::from_tag)
        .unwrap_or_else(detect_system_locale)
}

/// Parse `defaults read -g AppleLanguages` output, e.g. `(\n    "zh-Hans-CN",\n    "en-US"\n)`.
pub fn parse_macos_apple_languages(output: &str) -> Option<Locale> {
    for raw in output.lines() {
        let trimmed = raw
            .trim()
            .trim_matches(|c| matches!(c, '(' | ')' | ',' | '"'));
        if trimmed.is_empty() {
            continue;
        }
        return Some(if trimmed.to_ascii_lowercase().starts_with("zh") {
            Locale::Zh
        } else {
            Locale::En
        });
    }
    None
}

/// Parse POSIX locale strings like `zh_CN.UTF-8`, `en_US.UTF-8`, or colon-separated `LANGUAGE`.
pub fn parse_posix_locale(value: &str) -> Option<Locale> {
    let first = value.split(':').next()?.trim();
    if first.is_empty() || first.eq_ignore_ascii_case("C") || first.eq_ignore_ascii_case("POSIX") {
        return None;
    }
    Some(if first.to_ascii_lowercase().starts_with("zh") {
        Locale::Zh
    } else {
        Locale::En
    })
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn parses_apple_languages_and_posix_locales() {
        assert_eq!(
            parse_macos_apple_languages("(\n    \"zh-Hans-CN\",\n    \"en-US\"\n)\n"),
            Some(Locale::Zh)
        );
        assert_eq!(
            parse_macos_apple_languages("(\n    \"en-US\",\n    \"zh-Hans-CN\"\n)\n"),
            Some(Locale::En)
        );
        assert_eq!(parse_posix_locale("zh_CN.UTF-8"), Some(Locale::Zh));
        assert_eq!(parse_posix_locale("zh_TW:en_US"), Some(Locale::Zh));
        assert_eq!(parse_posix_locale("en_US.UTF-8"), Some(Locale::En));
        assert_eq!(parse_posix_locale("C"), None);
        assert_eq!(Locale::from_tag("zh-cn"), Some(Locale::Zh));
        assert_eq!(Locale::from_tag("en"), Some(Locale::En));
        assert_eq!(Locale::from_tag("system"), None);
    }
}
