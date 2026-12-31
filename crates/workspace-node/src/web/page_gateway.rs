//! Separate loopback origin and HTTP/WebSocket helpers for shared desktop pages.
//! Callers authenticate the browser with a one-time ticket exchanged for a scoped cookie.
use anyhow::{Context, Result, ensure};
use axum::{
    body::Body,
    extract::ws::Message,
    http::{HeaderMap, HeaderValue, Request, StatusCode},
    response::{IntoResponse, Response},
};
use futures_util::{SinkExt, StreamExt};
use std::{
    collections::{HashMap, HashSet},
    net::Ipv4Addr,
    sync::Arc,
    time::{Duration, Instant},
};
use tokio::sync::Mutex;
use tokio_tungstenite::{WebSocketStream, tungstenite::Message as Frame};
use tokio_util::sync::CancellationToken;
use uuid::Uuid;

/// Relay frames between the browser and an upstream WebSocket until either side
/// closes, access is cancelled, or `active` turns false.
pub(crate) async fn splice<S>(
    mut browser: axum::extract::ws::WebSocket,
    mut upstream: WebSocketStream<S>,
    cancel: CancellationToken,
    active: impl Fn() -> bool,
) where
    S: tokio::io::AsyncRead + tokio::io::AsyncWrite + Unpin,
{
    let mut check = tokio::time::interval(Duration::from_secs(1));
    loop {
        tokio::select! {
            _ = cancel.cancelled() => break,
            _ = check.tick() => { if !active() { break; } },
            frame = browser.recv() => {
                let frame = match frame {
                    Some(Ok(Message::Text(s))) => Frame::Text(s.as_str().into()),
                    Some(Ok(Message::Binary(b))) => Frame::Binary(b),
                    Some(Ok(Message::Ping(b))) => Frame::Ping(b),
                    Some(Ok(Message::Pong(b))) => Frame::Pong(b),
                    _ => break,
                };
                if !matches!(tokio::time::timeout(Duration::from_secs(10), upstream.send(frame)).await, Ok(Ok(()))) { break; }
            },
            frame = upstream.next() => {
                let frame = match frame {
                    Some(Ok(Frame::Text(s))) => Message::Text(s.as_str().into()),
                    Some(Ok(Frame::Binary(b))) => Message::Binary(b),
                    Some(Ok(Frame::Ping(b))) => Message::Ping(b),
                    Some(Ok(Frame::Pong(b))) => Message::Pong(b),
                    Some(Ok(Frame::Frame(_))) => continue,
                    _ => break,
                };
                if !matches!(tokio::time::timeout(Duration::from_secs(10), browser.send(frame)).await, Ok(Ok(()))) { break; }
            },
        }
    }
    let _ = tokio::time::timeout(Duration::from_secs(1), browser.send(Message::Close(None))).await;
    let _ = tokio::time::timeout(Duration::from_secs(1), upstream.close(None)).await;
}

fn connection_header(name: &str, headers: &HeaderMap) -> bool {
    headers
        .get_all("connection")
        .iter()
        .filter_map(|h| h.to_str().ok())
        .any(|v| v.split(',').any(|v| v.trim().eq_ignore_ascii_case(name)))
}

fn hop(name: &str, headers: &HeaderMap) -> bool {
    matches!(
        name,
        "connection"
            | "upgrade"
            | "keep-alive"
            | "proxy-authenticate"
            | "proxy-authorization"
            | "te"
            | "trailer"
            | "transfer-encoding"
    ) || connection_header(name, headers)
}

pub(crate) fn blocked_request(name: &str, headers: &HeaderMap) -> bool {
    hop(name, headers)
        || matches!(
            name,
            "host"
                | "authorization"
                | "cookie"
                | "referer"
                | "origin"
                | "forwarded"
                | "content-length"
                | "sec-websocket-extensions"
        )
        || name.starts_with("x-forwarded-")
        || name.starts_with("sec-fetch-")
}

pub(crate) fn blocked_response(name: &str, headers: &HeaderMap) -> bool {
    hop(name, headers)
        || matches!(
            name,
            "set-cookie"
                | "www-authenticate"
                | "access-control-allow-origin"
                | "access-control-allow-credentials"
                | "clear-site-data"
                | "x-frame-options"
        )
}

/// Session-bound desktop page leases. A browser receives only an opaque, scoped cookie.
#[derive(Clone, Default)]
pub struct Hub {
    entries: Arc<Mutex<HashMap<String, Entry>>>,
    stop: CancellationToken,
}

struct Entry {
    owner: String,
    prefix: String,
    page: crate::web::desktop_page::Page,
    initial_query: Option<String>,
    expires: Instant,
    claimed: bool,
    cancel: CancellationToken,
}

pub struct Access {
    pub owner: String,
    pub page: crate::web::desktop_page::Page,
    pub initial_query: Option<String>,
    pub cancel: CancellationToken,
}

pub struct Invitation {
    pub prefix: String,
    pub ticket: String,
}

impl Hub {
    /// A shared desktop's own web page, under a fresh one-time path.
    pub async fn issue_desktop(
        &self,
        owner: String,
        page: crate::web::desktop_page::Page,
    ) -> Result<Invitation> {
        self.issue_desktop_with_query(owner, page, None).await
    }

    pub async fn issue_desktop_with_query(
        &self,
        owner: String,
        page: crate::web::desktop_page::Page,
        initial_query: Option<String>,
    ) -> Result<Invitation> {
        ensure!(!self.stop.is_cancelled(), "Desktop page gateway stopped");
        let prefix = format!("/cranibox-app-{}-page/", Uuid::new_v4());
        let mut entries = self.entries.lock().await;
        entries.retain(|_, entry| {
            let keep = entry.expires > Instant::now() && entry.page.active();
            if !keep {
                entry.cancel.cancel();
            }
            keep
        });
        ensure!(entries.len() < 64, "Too many open desktop pages");
        let ticket = agent_workspace_runtime::config::token();
        entries.insert(
            ticket.clone(),
            Entry {
                owner,
                prefix: prefix.clone(),
                page,
                initial_query,
                expires: Instant::now() + Duration::from_secs(30),
                claimed: false,
                cancel: self.stop.child_token(),
            },
        );
        Ok(Invitation { prefix, ticket })
    }

    pub async fn claim(&self, ticket: &str, prefix: &str) -> Result<(String, Access)> {
        let mut entries = self.entries.lock().await;
        let entry = entries
            .get(ticket)
            .context("Desktop page link expired; reopen it")?;
        ensure!(
            !entry.claimed
                && entry.prefix == prefix
                && entry.expires > Instant::now()
                && entry.page.active(),
            "Desktop page link expired; reopen it"
        );
        let mut entry = entries.remove(ticket).unwrap();
        let cookie = agent_workspace_runtime::config::token();
        entry.claimed = true;
        entry.expires = Instant::now() + Duration::from_secs(12 * 3600);
        let access = Access {
            owner: entry.owner.clone(),
            page: entry.page.clone(),
            initial_query: entry.initial_query.clone(),
            cancel: entry.cancel.clone(),
        };
        entries.insert(cookie.clone(), entry);
        Ok((cookie, access))
    }

    pub async fn access(&self, cookie: &str, prefix: &str) -> Result<Access> {
        let entries = self.entries.lock().await;
        let entry = entries
            .get(cookie)
            .context("Desktop page session expired; reopen it")?;
        ensure!(
            entry.claimed
                && entry.prefix == prefix
                && entry.expires > Instant::now()
                && entry.page.active(),
            "Desktop page session expired; reopen it"
        );
        Ok(Access {
            owner: entry.owner.clone(),
            page: entry.page.clone(),
            initial_query: entry.initial_query.clone(),
            cancel: entry.cancel.clone(),
        })
    }

    pub async fn retain(&self, owners: &HashSet<String>) {
        self.entries.lock().await.retain(|_, entry| {
            let keep = owners.contains(&entry.owner)
                && entry.expires > Instant::now()
                && entry.page.active();
            if !keep {
                entry.cancel.cancel();
            }
            keep
        });
    }

    pub fn shutdown(&self) {
        self.stop.cancel();
    }
}

/// All desktop page paths have one strict segment; unrelated HTTP routes never enter here.
pub fn prefix(path: &str) -> Option<&str> {
    let segment = path.strip_prefix("/cranibox-app-")?.split('/').next()?;
    let (id, kind) = segment.rsplit_once('-')?;
    if Uuid::parse_str(id).is_err() || kind != "page" {
        return None;
    }
    let end = 1 + "cranibox-app-".len() + segment.len();
    (path.as_bytes().get(end) == Some(&b'/')).then(|| &path[..end + 1])
}

pub fn cookie(headers: &HeaderMap) -> Option<&str> {
    headers
        .get("cookie")?
        .to_str()
        .ok()?
        .split(';')
        .map(str::trim)
        .find_map(|s| s.strip_prefix("cranibox_application="))
}

pub fn claimed_response(prefix: &str, cookie: &str, secure: bool) -> Response {
    claimed_response_at(prefix, None, cookie, secure)
}

pub fn claimed_response_at(
    prefix: &str,
    initial_query: Option<&str>,
    cookie: &str,
    secure: bool,
) -> Response {
    let location = match initial_query {
        Some(q) if !q.is_empty() => format!("{prefix}?{q}"),
        _ => prefix.to_owned(),
    };
    let mut response = (StatusCode::SEE_OTHER, [("location", location)]).into_response();
    let cookie = format!(
        "cranibox_application={cookie}; Path={prefix}; HttpOnly; SameSite=Strict{}",
        if secure { "; Secure" } else { "" }
    );
    response
        .headers_mut()
        .insert("set-cookie", HeaderValue::from_str(&cookie).unwrap());
    response
        .headers_mut()
        .insert("cache-control", HeaderValue::from_static("no-store"));
    response
        .headers_mut()
        .insert("referrer-policy", HeaderValue::from_static("no-referrer"));
    response
}

static SHARED_GATEWAY: tokio::sync::OnceCell<Gateway> = tokio::sync::OnceCell::const_new();

pub async fn shared_gateway() -> Result<&'static Gateway> {
    SHARED_GATEWAY.get_or_try_init(Gateway::start).await
}

/// Native clients use a separate ephemeral loopback origin, owned by the process.
pub struct Gateway {
    hub: Hub,
    origin: String,
}

impl Drop for Gateway {
    fn drop(&mut self) {
        self.hub.shutdown();
    }
}

impl Gateway {
    pub async fn start() -> Result<Self> {
        let listener = tokio::net::TcpListener::bind((Ipv4Addr::LOCALHOST, 0)).await?;
        let origin = format!("http://{}", listener.local_addr()?);
        let hub = Hub::default();
        let router = axum::Router::new()
            .fallback(axum::routing::any(native_request))
            .with_state((hub.clone(), origin.clone()));
        let stop = hub.stop.clone();
        let maintenance = hub.clone();
        tokio::spawn(async move {
            let mut check = tokio::time::interval(Duration::from_secs(1));
            loop {
                tokio::select! {
                    _ = maintenance.stop.cancelled() => break,
                    _ = check.tick() => maintenance.retain(&HashSet::from(["native".into()])).await,
                }
            }
        });
        tokio::spawn(async move {
            let server = axum::serve(listener, router)
                .with_graceful_shutdown(stop.clone().cancelled_owned());
            tokio::select! {
                _ = stop.cancelled() => {},
                _ = server => {},
            }
        });
        Ok(Self { hub, origin })
    }

    /// A shared desktop's own web page; the URL works once, in any local browser.
    pub async fn open_desktop(&self, page: crate::web::desktop_page::Page) -> Result<String> {
        self.open_desktop_with_query(page, None).await
    }

    pub async fn open_desktop_with_query(
        &self,
        page: crate::web::desktop_page::Page,
        initial_query: Option<String>,
    ) -> Result<String> {
        page.enable_native_clipboard();
        self.hub.retain(&HashSet::from(["native".into()])).await;
        let invitation = self
            .hub
            .issue_desktop_with_query("native".into(), page, initial_query)
            .await?;
        Ok(format!(
            "{}{}?open={}",
            self.origin, invitation.prefix, invitation.ticket
        ))
    }
}

async fn native_request(
    axum::extract::State((hub, origin)): axum::extract::State<(Hub, String)>,
    request: Request<Body>,
) -> Response {
    let run = async {
        let expected = origin.strip_prefix("http://").unwrap();
        ensure!(
            request.headers().get("host").and_then(|v| v.to_str().ok()) == Some(expected),
            "Host rejected"
        );
        let prefix = prefix(request.uri().path())
            .context("Desktop page not found")?
            .to_owned();
        if let Some(query) = request.uri().query() {
            let parameters: Vec<_> = url::form_urlencoded::parse(query.as_bytes()).collect();
            if parameters.iter().any(|(key, _)| key == "open") {
                ensure!(
                    request.method() == "GET" && parameters.len() == 1,
                    "Invalid desktop page link"
                );
                let (cookie, access) = hub.claim(&parameters[0].1, &prefix).await?;
                return Ok(claimed_response_at(
                    &prefix,
                    access.initial_query.as_deref(),
                    &cookie,
                    false,
                ));
            }
        }
        let request_origin = request
            .headers()
            .get("origin")
            .and_then(|v| v.to_str().ok());
        ensure!(
            request_origin.is_none_or(|v| v == origin),
            "Origin rejected"
        );
        ensure!(
            request
                .headers()
                .get("sec-fetch-site")
                .is_none_or(|v| v != "cross-site"),
            "Cross-site request rejected"
        );
        ensure!(
            request.method() == "GET"
                || request.method() == "HEAD"
                || request_origin == Some(origin.as_str()),
            "Origin required"
        );
        let access = hub
            .access(
                cookie(request.headers()).context("Open this desktop again")?,
                &prefix,
            )
            .await?;
        access.page.forward(request, &prefix, access.cancel).await
    }
    .await;
    match run {
        Ok(response) => response,
        Err(error) => (StatusCode::FORBIDDEN, error.to_string()).into_response(),
    }
}
