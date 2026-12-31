use anyhow::{Context, Result, ensure};
use serde_json::Value;
use std::sync::atomic::{AtomicU64, Ordering};
use tauri::Manager;
use url::Url;

static EXTEND_WINDOW_SEQ: AtomicU64 = AtomicU64::new(1);

fn invitation(value: &str) -> Result<Url> {
    let url = Url::parse(value).context("Invalid desktop link")?;
    ensure!(
        url.scheme() == "http"
            && url.host_str() == Some("127.0.0.1")
            && url.port().is_some_and(|p| p > 0)
            && url.username().is_empty()
            && url.password().is_none()
            && url.fragment().is_none()
            && cranibox_node::web::page_gateway::prefix(url.path()) == Some(url.path())
            && url
                .query()
                .and_then(|q| q.strip_prefix("open="))
                .is_some_and(|key| key.len() == 64 && key.bytes().all(|b| b.is_ascii_hexdigit())),
        "Invalid desktop invitation"
    );
    Ok(url)
}

pub(super) fn show(app: &tauri::AppHandle, body: &Value, create: bool) -> Result<Value> {
    let node = body["node"].as_str().context("Missing desktop node")?;
    ensure!(
        agent_workspace_runtime::protocol::valid_node_id(node),
        "Invalid desktop node"
    );
    let extend = body["extend"].as_bool().unwrap_or(false);
    let close = body["close"].as_bool().unwrap_or(false);
    let fullscreen = body["fullscreen"].as_bool().unwrap_or(false);

    if extend {
        let prefix = format!("extend-{node}-");
        let legacy = format!("extend-{node}");
        let existing: Vec<_> = app
            .webview_windows()
            .into_iter()
            .filter(|(lbl, _)| lbl == &legacy || lbl.starts_with(&prefix))
            .map(|(_, w)| w)
            .collect();
        if close {
            for w in existing {
                let _ = w.set_fullscreen(false);
                let _ = w.destroy();
            }
            return Ok(Value::Bool(true));
        }
        if !create {
            if let Some(window) = existing.into_iter().next() {
                window.unminimize()?;
                window.show()?;
                window.set_focus()?;
                if fullscreen {
                    let _ = window.set_fullscreen(true);
                }
                return Ok(Value::Bool(true));
            }
            return Ok(Value::Bool(false));
        }
        // Always replace stale extend windows so re-extending lands on the fresh gateway ticket.
        for w in existing {
            let _ = w.set_fullscreen(false);
            let _ = w.destroy();
        }
        let url = invitation(body["url"].as_str().unwrap_or_default())?;
        let origin = url.origin();
        let path = url.path().to_owned();
        let title = body["title"]
            .as_str()
            .map(str::trim)
            .filter(|s| !s.is_empty())
            .unwrap_or("Extended display · CraniBox");
        let seq = EXTEND_WINDOW_SEQ.fetch_add(1, Ordering::Relaxed);
        let label = format!("extend-{node}-{seq}");
        let window = tauri::WebviewWindowBuilder::new(app, label, tauri::WebviewUrl::External(url))
            .title(title)
            .inner_size(1280.0, 800.0)
            .min_inner_size(480.0, 320.0)
            .on_navigation(move |next| next.origin() == origin && next.path().starts_with(&path))
            .build()?;
        if fullscreen {
            let _ = window.set_fullscreen(true);
        }
        return Ok(Value::Bool(true));
    }

    let label = format!("desktop-{node}");
    if let Some(window) = app.get_webview_window(&label) {
        window.unminimize()?;
        window.show()?;
        window.set_focus()?;
    } else if create {
        let url = invitation(body["url"].as_str().unwrap_or_default())?;
        let origin = url.origin();
        let path = url.path().to_owned();
        let title = body["title"]
            .as_str()
            .map(str::trim)
            .filter(|s| !s.is_empty())
            .unwrap_or("Remote desktop · CraniBox");
        tauri::WebviewWindowBuilder::new(app, label, tauri::WebviewUrl::External(url))
            .title(title)
            .inner_size(1280.0, 800.0)
            .min_inner_size(480.0, 320.0)
            .on_navigation(move |next| next.origin() == origin && next.path().starts_with(&path))
            .build()?;
    } else {
        return Ok(Value::Bool(false));
    }
    Ok(Value::Bool(true))
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn accepts_only_gateway_invitations() {
        let link = format!(
            "http://127.0.0.1:7378/cranibox-app-12345678-1234-1234-1234-123456789012-page/?open={}",
            "a".repeat(64)
        );
        assert!(invitation(&link).is_ok());
        for bad in [
            link.replace("127.0.0.1", "example.org"),
            link.replace("/?", "/api/?"),
            link.replace("open=", "token="),
            format!("{link}&foo=1"),
            format!("{link}#frag"),
        ] {
            assert!(invitation(&bad).is_err());
        }
    }
}
