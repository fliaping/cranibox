//! Native surfaces share the App API's expiry and decision checks.
use crate::{AppState, show_at};
use cranibox_node_desktop::i18n::Locale;
use serde_json::{Value, json};
use std::collections::{BTreeMap, BTreeSet};
use std::sync::Arc;
use tauri::{
    Manager,
    menu::{MenuItem, Submenu},
};
#[cfg(not(target_os = "macos"))]
use tauri_plugin_notification::{Action, ActionType, NotificationExt};

#[cfg(target_os = "macos")]
#[path = "mac_notifications.rs"]
mod native;
#[cfg(target_os = "macos")]
pub use native::badge;

pub fn inbox(app: &tauri::AppHandle) {
    if show_at(app, Some("/#/app/inbox"))
        && let Some(window) = app.get_webview_window("main")
    {
        let _ = window.eval("location.hash = '/app/inbox'");
    }
}

fn remote_window(app: &tauri::AppHandle) {
    if show_at(app, Some("/#/app/approvals"))
        && let Some(window) = app.get_webview_window("main")
    {
        let _ = window.eval("location.hash = '/app/approvals'");
    }
}

#[cfg(target_os = "linux")]
fn notification_id(kind: &str, id: &str) -> i32 {
    use std::hash::{DefaultHasher, Hash, Hasher};
    let mut hash = DefaultHasher::new();
    (kind, id).hash(&mut hash);
    hash.finish() as i32
}

fn send(
    app: &tauri::AppHandle,
    kind: &'static str,
    id: &str,
    title: &str,
    body: &str,
    actionable: bool,
) -> bool {
    #[cfg(target_os = "macos")]
    {
        let _ = app;
        native::send(kind, id, title, body, actionable);
        true
    }
    #[cfg(not(target_os = "macos"))]
    {
        let mut notification = app
            .notification()
            .builder()
            .title(title)
            .body(body)
            .extra(kind, id);
        #[cfg(target_os = "linux")]
        {
            notification = notification.id(notification_id(kind, id));
        }
        if actionable {
            notification = notification.action_type_id("approval");
        }
        if let Err(error) = notification.show() {
            eprintln!("Post approval notification: {error}");
            return false;
        }
        true
    }
}

fn remove(_app: &tauri::AppHandle, _kind: &str, _id: &str) {
    #[cfg(target_os = "macos")]
    native::remove(_kind, _id);
    #[cfg(target_os = "linux")]
    let _ = _app
        .notification()
        .remove_active(vec![notification_id(_kind, _id)]);
}

fn retire(
    app: &tauri::AppHandle,
    seen: &mut BTreeSet<String>,
    active: &BTreeSet<String>,
    kind: &str,
) {
    for key in seen.difference(active) {
        remove(app, kind, key);
    }
    seen.retain(|key| active.contains(key));
}

fn capability(locale: Locale, request: &Value) -> &'static str {
    match request["capability"].as_str().unwrap_or("") {
        "messages" => locale.text("消息与任务", "Messages & tasks"),
        "terminals" => locale.text("终端", "Terminal"),
        "exec" => locale.text("执行命令", "Run commands"),
        "projects" => locale.text("项目", "Projects"),
        "desktop" => locale.text("远程桌面", "Remote desktop"),
        "computer" => "Computer Use",
        "browser" => locale.text("浏览器", "Browser"),
        "update" => locale.text("远程更新", "Remote update"),
        "port_forward" => locale.text("端口转发", "Port forwarding"),
        "spaces" => locale.text("虚拟空间", "Virtual spaces"),
        "activity" => locale.text("活动与同步", "Activity & sync"),
        "llm" => locale.text("模型调用", "Model access"),
        "vault" => locale.text("凭据同步", "Credential sync"),
        _ => locale.text("设备功能", "Device access"),
    }
}

/// A failed poll is not an empty inbox. Keep known requests on unreachable devices
/// until their expiry, then drop the badge even if the device is still offline.
#[derive(Default)]
pub struct RemoteQueue {
    pending: BTreeMap<(String, String), u64>,
}

impl RemoteQueue {
    fn reconcile(
        &mut self,
        view: &Value,
        now: u64,
        mut post: impl FnMut(&str, &str, &Value),
    ) -> Vec<String> {
        let mut retired = Vec::new();
        let mut next = BTreeMap::new();
        let mut unavailable = BTreeSet::new();
        for device in view["devices"].as_array().into_iter().flatten() {
            let Some(node) = device["node"].as_str() else {
                continue;
            };
            if device["online"] == false || !device["error"].is_null() {
                unavailable.insert(node);
                continue;
            }
            for entry in device["requests"].as_array().into_iter().flatten() {
                let request = &entry["request"];
                let Some(id) = request["id"].as_str() else {
                    continue;
                };
                let expires = request["expires_at"].as_u64().unwrap_or(now + 120);
                if expires <= now {
                    continue;
                }
                let key = (node.to_owned(), id.to_owned());
                if !self.pending.contains_key(&key) && !next.contains_key(&key) {
                    post(
                        &format!("{node}:{id}"),
                        device["name"].as_str().unwrap_or(node),
                        request,
                    );
                }
                next.insert(key, expires);
            }
        }
        for (key, expires) in &self.pending {
            if *expires > now && (view.is_null() || unavailable.contains(key.0.as_str())) {
                next.insert(key.clone(), *expires);
            }
            if !next.contains_key(key) {
                retired.push(format!("{}:{}", key.0, key.1));
            }
        }
        self.pending = next;
        retired
    }

    pub fn refresh(&mut self, app: &tauri::AppHandle, locale: Locale, view: &Value) -> u64 {
        let now = std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .unwrap_or_default()
            .as_secs();
        let retired = self.reconcile(view, now, |id, device, request| {
            let name = capability(locale, request);
            let body = match locale {
                Locale::Zh => format!("{device} · {name}，点击查看并决定"),
                Locale::En => format!("{device} · {name}. Click to review."),
            };
            send(
                app,
                "remote_request",
                id,
                locale.text(
                    "CraniBox · 其他设备待审批",
                    "CraniBox · Review another device",
                ),
                &body,
                false,
            );
        });
        for id in retired {
            remove(app, "remote_request", &id);
        }
        self.pending.len() as u64
    }
}

pub fn access_refresh(
    app: &tauri::AppHandle,
    locale: Locale,
    pending: &[Value],
    seen: &mut BTreeSet<String>,
) {
    let active = pending
        .iter()
        .filter_map(|r| r["id"].as_str().map(str::to_owned))
        .collect();
    retire(app, seen, &active, "access_request");
    for request in pending {
        let Some(id) = request["id"].as_str() else {
            continue;
        };
        if seen.contains(id) {
            continue;
        }
        let capability = capability(locale, request);
        let name = request["name"]
            .as_str()
            .unwrap_or_else(|| locale.text("设备", "Device"));
        let body = match locale {
            Locale::Zh => format!("{name} 请求使用{capability}"),
            Locale::En => format!("{name} requests {capability}"),
        };
        if send(
            app,
            "access_request",
            id,
            locale.text("CraniBox · 访问请求", "CraniBox · Access request"),
            &body,
            false,
        ) {
            seen.insert(id.to_owned());
        }
        inbox(app);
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

#[cfg(target_os = "macos")]
pub fn setup(app: &tauri::AppHandle, locale: Locale) -> tauri_plugin_notification::Result<()> {
    native::setup(app, locale);
    Ok(())
}

#[cfg(not(target_os = "macos"))]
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
                inbox(&handle);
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
    retire(app, seen, &active, "approval_id");
    for (index, card) in cards.iter().enumerate() {
        let Some(id) = card["id"].as_str() else {
            continue;
        };
        if !seen.contains(id) {
            // Keep message content and command details off the lock screen.
            let actions = &card["actions"];
            let actionable = ["allow_once", "deny"].iter().all(|decision| {
                actions
                    .as_array()
                    .is_some_and(|items| items.iter().any(|v| v == *decision))
            });
            let body = match card["kind"].as_str() {
                Some("pairing") => locale.text(
                    "有新设备请求配对，请核对设备信息",
                    "Check the device details before pairing",
                ),
                Some("agent_tool") => {
                    locale.text("Agent 请求使用工具", "An agent wants to use a tool")
                }
                Some("computer_use") => locale.text(
                    "有请求需要操作你的屏幕",
                    "A request needs control of your screen",
                ),
                Some("model_write") => locale.text(
                    "有请求需要修改模型配置",
                    "A request needs to change model settings",
                ),
                _ => locale.text(
                    "有新的请求等待你的决定",
                    "A new request needs your decision",
                ),
            };
            if send(
                app,
                "approval_id",
                id,
                locale.text("CraniBox · 待审批", "CraniBox · Approval needed"),
                body,
                actionable,
            ) {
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

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn remote_alerts_survive_poll_errors_but_retire_on_decision_or_expiry() {
        let mut queue = RemoteQueue::default();
        let mut alerts = Vec::new();
        let mut record = |key: &str, _: &str, _: &Value| alerts.push(key.to_owned());
        let view = json!({"devices":[
            {"node":"a", "online":true, "requests":[{"request":{"id":"1","expires_at":10}}]},
            {"node":"b", "online":true, "requests":[{"request":{"id":"1","expires_at":20}}]}
        ]});
        queue.reconcile(&view, 1, &mut record);
        queue.reconcile(&Value::Null, 2, &mut record);
        queue.reconcile(
            &json!({"devices":[{"node":"a","online":false}, {"node":"b","error":"timeout"}]}),
            3,
            &mut record,
        );
        assert_eq!(queue.pending.len(), 2);
        queue.reconcile(&view, 4, &mut record);
        assert_eq!(queue.reconcile(&Value::Null, 10, &mut record), ["a:1"]);
        assert_eq!(queue.pending.len(), 1);
        queue.reconcile(&view, 11, &mut record);
        queue.reconcile(
            &json!({"devices":[{"node":"b","online":true,"requests":[]}]}),
            12,
            &mut record,
        );
        assert!(queue.pending.is_empty());
        assert_eq!(alerts, ["a:1", "b:1"]);
    }
}
