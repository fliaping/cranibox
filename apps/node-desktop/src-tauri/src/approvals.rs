//! Native surfaces share the App API's expiry and decision checks.
use crate::{AppState, show_at};
use cranibox_node_desktop::i18n::Locale;
use serde_json::{Value, json};
use std::collections::BTreeSet;
use std::sync::Arc;
use tauri::{
    Manager,
    menu::{MenuItem, Submenu},
};
use tauri_plugin_notification::{Action, ActionType, NotificationExt};

pub fn inbox(app: &tauri::AppHandle) {
    // A new window opens on the page itself; an existing one moves there.
    if show_at(app, Some("/app/inbox"))
        && let Some(window) = app.get_webview_window("main")
    {
        let _ = window.eval("location.assign('/app/inbox')");
    }
}

fn access_window(app: &tauri::AppHandle) {
    if show_at(app, Some("/#/app/access-log"))
        && let Some(window) = app.get_webview_window("main")
    {
        let _ = window.eval("location.hash = '/app/access-log'");
    }
}

fn remote_window(app: &tauri::AppHandle) {
    if show_at(app, Some("/#/app/approvals"))
        && let Some(window) = app.get_webview_window("main")
    {
        let _ = window.eval("location.hash = '/app/approvals'");
    }
}

/// Requests waiting on the owner's other devices. The notification only says that
/// something waits; deciding needs the recovery passphrase in the approvals page.
pub fn remote_refresh(
    app: &tauri::AppHandle,
    locale: Locale,
    view: &Value,
    seen: &mut BTreeSet<String>,
) {
    let waiting: BTreeSet<String> = view["devices"]
        .as_array()
        .into_iter()
        .flatten()
        .flat_map(|device| device["requests"].as_array().into_iter().flatten())
        .filter_map(|item| item["request"]["id"].as_str().map(str::to_owned))
        .collect();
    let new = waiting.iter().filter(|id| !seen.contains(*id)).count();
    *seen = waiting;
    if new == 0 {
        return;
    }
    let _ = app
        .notification()
        .builder()
        .title(locale.text(
            "Cranibox · 其他设备待批准",
            "Cranibox · Approval on another device",
        ))
        .body(locale.text(
            "另一台设备上有请求等你批准",
            "A request on another device needs your approval",
        ))
        .extra("remote_request", new)
        .show();
}

/// Access requests use the existing notification plugin; decisions stay in the local dialog.
pub fn access_refresh(
    app: &tauri::AppHandle,
    locale: Locale,
    pending: &[Value],
    seen: &mut BTreeSet<String>,
) {
    let active: BTreeSet<_> = pending
        .iter()
        .filter_map(|r| r["id"].as_str().map(str::to_owned))
        .collect();
    seen.retain(|id| active.contains(id));
    for request in pending {
        let Some(id) = request["id"].as_str() else {
            continue;
        };
        if !seen.insert(id.to_owned()) {
            continue;
        }
        let capability = match request["capability"].as_str().unwrap_or("") {
            "messages" => locale.text("消息与任务", "Messages & tasks"),
            "terminals" => locale.text("终端", "Terminal"),
            "exec" => locale.text("执行命令", "Run commands"),
            "projects" => locale.text("项目", "Projects"),
            "desktop" => locale.text("远程桌面", "Remote desktop"),
            "computer" => "Computer Use",
            "browser" => locale.text("浏览器", "Browser"),
            "update" => locale.text("远程更新", "Remote update"),
            "spaces" => locale.text("虚拟空间", "Virtual spaces"),
            "activity" => locale.text("活动与同步", "Activity & sync"),
            "llm" => locale.text("模型调用", "Model access"),
            "vault" => locale.text("凭据同步", "Credential sync"),
            _ => locale.text("设备功能", "Device access"),
        };
        let name = request["name"]
            .as_str()
            .unwrap_or_else(|| locale.text("设备", "Device"));
        let body = match locale {
            Locale::Zh => format!("{name} 请求使用{capability}"),
            Locale::En => format!("{name} requests {capability}"),
        };
        let _ = app
            .notification()
            .builder()
            .title(locale.text("Cranibox · 访问请求", "Cranibox · Access request"))
            .body(body)
            .extra("access_request", id)
            .show();
        // Notification permission can be denied; the local approval window must still open.
        access_window(app);
    }
}

pub fn decide(app: &tauri::AppHandle, id: String, decision: String) {
    let handle = app.clone();
    let state = app.state::<Arc<AppState>>().inner().clone();
    tauri::async_runtime::spawn(async move {
        // Never trust a stale tray item or notification: the service rechecks
        // the current queue, expiration and offered actions before release.
        if crate::managed::dispatch(
            &state,
            "POST",
            &format!("/approvals/{id}"),
            json!({"decision":decision}),
        )
        .await
        .is_err()
        {
            inbox(&handle);
        }
    });
}

pub fn setup(app: &tauri::AppHandle, locale: Locale) -> tauri_plugin_notification::Result<()> {
    app.notification().register_action_types(vec![
        ActionType::builder("approval")
            .actions(vec![
                Action::builder("allow_once", locale.text("允许一次", "Allow once"))
                    .requires_authentication(true)
                    .build(),
                Action::builder("deny", locale.text("拒绝", "Deny"))
                    .requires_authentication(true)
                    .destructive(true)
                    .build(),
            ])
            .build(),
    ])?;
    let handle = app.clone();
    app.notification().on_action(move |action| {
        if action
            .notification()
            .is_some_and(|n| n.extra().contains_key("remote_request"))
        {
            if action.action_id() != "dismiss" {
                remote_window(&handle);
            }
            return;
        }
        if action
            .notification()
            .is_some_and(|n| n.extra().contains_key("access_request"))
        {
            if action.action_id() != "dismiss" {
                access_window(&handle);
            }
            return;
        }
        if matches!(action.action_id(), "allow_once" | "deny")
            && let Some(id) = action
                .notification()
                .and_then(|n| n.extra().get("approval_id"))
                .and_then(Value::as_str)
        {
            decide(&handle, id.to_owned(), action.action_id().to_owned());
            return;
        }
        if action.action_id() != "dismiss" {
            inbox(&handle);
        }
    })
}

pub fn refresh(
    app: &tauri::AppHandle,
    locale: Locale,
    menu: &Submenu<tauri::Wry>,
    cards: &[Value],
    seen: &mut BTreeSet<String>,
) -> tauri::Result<()> {
    for item in menu.items()? {
        menu.remove(&item)?;
    }
    let active: BTreeSet<_> = cards
        .iter()
        .filter_map(|c| c["id"].as_str().map(str::to_owned))
        .collect();
    seen.retain(|id| active.contains(id));
    for (index, card) in cards.iter().enumerate() {
        let Some(id) = card["id"].as_str() else {
            continue;
        };
        if !seen.contains(id) {
            // Keep message content and command details off the lock screen.
            if app
                .notification()
                .builder()
                .title(locale.text("Cranibox · 待审批", "Cranibox · Approval needed"))
                .body(locale.text(
                    "有新的请求等待你的决定",
                    "A new request needs your decision",
                ))
                .action_type_id("approval")
                .extra("approval_id", id)
                .show()
                .is_ok()
            {
                seen.insert(id.to_owned());
            }
        }
        if index >= 5 {
            continue;
        }
        let title = match locale {
            Locale::Zh => format!("请求 {}", index + 1),
            Locale::En => format!("Request {}", index + 1),
        };
        let entry = Submenu::with_id(app, format!("request:{id}"), title, true)?;
        for (decision, label) in [
            ("allow_once", locale.text("允许一次", "Allow once")),
            ("deny", locale.text("拒绝", "Deny")),
        ] {
            if card["actions"]
                .as_array()
                .is_some_and(|items| items.iter().any(|v| v == decision))
            {
                entry.append(&MenuItem::with_id(
                    app,
                    format!("approval:{decision}:{id}"),
                    label,
                    true,
                    None::<&str>,
                )?)?;
            }
        }
        menu.append(&entry)?;
    }
    menu.set_enabled(!cards.is_empty())?;
    Ok(())
}
