//! Signed macOS bundles use UserNotifications so alerts work even with a closed webview.
use super::{decide, inbox, remote_window};
use cranibox_node_desktop::i18n::Locale;
use std::ffi::{CStr, CString, c_char};
use std::sync::OnceLock;

static APP: OnceLock<tauri::AppHandle> = OnceLock::new();

type Handler = extern "C" fn(*const c_char, *const c_char, *const c_char);

unsafe extern "C" {
    fn cb_notifications_setup(handler: Handler, allow: *const c_char, deny: *const c_char);
    fn cb_notify(
        kind: *const c_char,
        id: *const c_char,
        title: *const c_char,
        body: *const c_char,
        actionable: bool,
    );
    fn cb_notification_remove(key: *const c_char);
    fn cb_badge(count: u64);
}

fn string(text: &str) -> CString {
    CString::new(text.replace('\0', "")).expect("removed embedded NULs")
}

extern "C" fn response(kind: *const c_char, id: *const c_char, action: *const c_char) {
    let Some(app) = APP.get() else { return };
    // The delegate supplies non-null UTF-8 strings for the duration of this call.
    let copy = |s| unsafe { CStr::from_ptr(s) }.to_string_lossy().into_owned();
    let (kind, id, action) = (copy(kind), copy(id), copy(action));
    let _ = app.run_on_main_thread(move || match (kind.as_str(), action.as_str()) {
        ("approval_id", "allow_once" | "deny") => decide(app, id, action),
        ("remote_request", _) => remote_window(app),
        _ => inbox(app),
    });
}

pub fn setup(app: &tauri::AppHandle, locale: Locale) {
    let _ = APP.set(app.clone());
    let allow = string(locale.text("允许一次", "Allow once"));
    let deny = string(locale.text("拒绝", "Deny"));
    // All strings passed to the native bridge are copied synchronously.
    unsafe { cb_notifications_setup(response, allow.as_ptr(), deny.as_ptr()) };
}

pub fn send(kind: &str, id: &str, title: &str, body: &str, actionable: bool) {
    let [kind, id, title, body] = [kind, id, title, body].map(string);
    unsafe {
        cb_notify(
            kind.as_ptr(),
            id.as_ptr(),
            title.as_ptr(),
            body.as_ptr(),
            actionable,
        )
    };
}

pub fn remove(kind: &str, id: &str) {
    let key = string(&format!("{kind}:{id}"));
    unsafe { cb_notification_remove(key.as_ptr()) };
}

pub fn badge(count: u64) {
    unsafe { cb_badge(count) };
}
