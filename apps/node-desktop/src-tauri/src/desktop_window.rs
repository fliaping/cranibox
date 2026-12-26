use anyhow::{Context, Result, ensure};
use serde_json::Value;
use tauri::Manager;
use url::Url;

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
    let label = format!("desktop-{node}");
    if let Some(window) = app.get_webview_window(&label) {
        window.unminimize()?;
        window.show()?;
        window.set_focus()?;
    } else if create {
        let url = invitation(body["url"].as_str().unwrap_or_default())?;
        let origin = url.origin();
        let path = url.path().to_owned();
        tauri::WebviewWindowBuilder::new(app, label, tauri::WebviewUrl::External(url))
            .title("Remote desktop · CraniBox")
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
