//! A shared desktop's own web interface (TailRemote or Selkies), shown on an isolated
//! loopback origin. HTTP and WebSocket traffic pass through the authorized peer tunnel.
use super::page_gateway::{blocked_request, blocked_response, splice};
use crate::local::LocalNode;
use agent_workspace_runtime::{peers::desktop::Stream, protocol::valid_node_id};
use anyhow::{Context, Result, bail, ensure};
use axum::{
    body::Body,
    extract::{FromRequestParts, WebSocketUpgrade},
    http::{HeaderMap, HeaderValue, Request, StatusCode},
    response::{IntoResponse, Response},
};
use futures_util::StreamExt;
use hyper::client::conn::http1::SendRequest;
use hyper_util::rt::TokioIo;
use serde::Deserialize;
use serde_json::Value;
use std::{
    path::PathBuf,
    sync::{Arc, Mutex},
    time::Duration,
};
use tokio_tungstenite::{
    WebSocketStream,
    tungstenite::{handshake::derive_accept_key, protocol::Role},
};
use tokio_util::sync::CancellationToken;

/// Idle HTTP connections kept per open desktop page.
const IDLE: usize = 6;

#[derive(Clone)]
pub enum Source {
    Local(Arc<LocalNode>),
    Peer { peers: PathBuf, node: String },
}

impl Source {
    async fn page(&self) -> Result<Stream> {
        match self {
            Self::Local(local) => local.desktop_page().await,
            Self::Peer { peers, node } => {
                agent_workspace_runtime::peers::Store::new(peers.clone())
                    .route(node)?
                    .api(node)?
                    .desktop_page(node)
                    .await
            }
        }
    }

    async fn udp(&self, port: u16) -> Result<Option<Stream>> {
        match self {
            // Same machine: the browser already reaches 127.0.0.1:<port> directly.
            Self::Local(_) => Ok(None),
            Self::Peer { peers, node } => {
                let stream = agent_workspace_runtime::peers::Store::new(peers.clone())
                    .route(node)?
                    .api(node)?
                    .desktop_udp(node, port)
                    .await?;
                Ok(Some(stream))
            }
        }
    }
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct Options {
    node: String,
    #[serde(default)]
    local: bool,
}

impl super::Services {
    /// Open the desktop of `{node, local}` for its web page. `ancestors` may frame it.
    pub async fn desktop_page(&self, body: Value, ancestors: String) -> Result<Page> {
        let options: Options = serde_json::from_value(body)?;
        ensure!(valid_node_id(&options.node), "invalid node ID");
        let source = if options.local {
            let local = self.local()?;
            ensure!(local.id == options.node, "local node identity mismatch");
            Source::Local(local.clone())
        } else {
            Source::Peer {
                peers: self.peers.clone(),
                node: options.node,
            }
        };
        Page::open(source, ancestors).await
    }
}

#[derive(Clone)]
pub struct Page(Arc<Inner>);

struct Inner {
    protocol: &'static str,
    source: Source,
    idle: Mutex<Vec<SendRequest<Body>>>,
    /// Maps remote TailRTC UDP port -> local viewer loopback UDP bridge port.
    udp_bridges: Mutex<std::collections::HashMap<u16, u16>>,
    ancestors: String,
    stop: CancellationToken,
}

impl Drop for Inner {
    fn drop(&mut self) {
        self.stop.cancel();
    }
}

async fn handshake(stream: Stream) -> Result<SendRequest<Body>> {
    let (sender, connection) =
        hyper::client::conn::http1::handshake(TokioIo::new(stream.into_io())).await?;
    tokio::spawn(async move {
        let _ = connection.with_upgrades().await;
    });
    Ok(sender)
}

impl Page {
    /// Connects once so that offline targets and missing grants fail before the page opens.
    pub async fn open(source: Source, ancestors: String) -> Result<Self> {
        let stream = source.page().await?;
        use agent_workspace_runtime::peers::config::DesktopProtocol;
        let protocol = match stream.page_protocol {
            Some(DesktopProtocol::Selkies) => "selkies",
            Some(DesktopProtocol::Tailremote) => "tailremote",
            None => "unknown",
        };
        let idle = Mutex::new(vec![handshake(stream).await?]);
        Ok(Self(Arc::new(Inner {
            source,
            protocol,
            idle,
            udp_bridges: Mutex::default(),
            ancestors,
            stop: CancellationToken::new(),
        })))
    }

    pub fn protocol(&self) -> &'static str {
        self.0.protocol
    }

    pub fn active(&self) -> bool {
        !self.0.stop.is_cancelled()
    }

    pub async fn forward(
        &self,
        request: Request<Body>,
        prefix: &str,
        cancel: CancellationToken,
    ) -> Result<Response> {
        ensure!(
            !cancel.is_cancelled() && self.active(),
            "Desktop page closed; reconnect from Cranibox"
        );
        let relative = request
            .uri()
            .path()
            .strip_prefix(prefix)
            .context("Invalid desktop page path")?
            .to_owned();
        let mut response = self.proxy_http(request, prefix, &relative, cancel).await?;
        response.headers_mut().append(
            "content-security-policy",
            HeaderValue::from_str(&format!("frame-ancestors {}", self.0.ancestors))?,
        );
        Ok(response)
    }

    async fn connection(&self) -> Result<SendRequest<Body>> {
        handshake(self.0.source.page().await?).await
    }

    async fn idle(&self) -> Result<SendRequest<Body>> {
        loop {
            let Some(mut sender) = self.0.idle.lock().unwrap().pop() else {
                break;
            };
            if !sender.is_closed()
                && matches!(
                    tokio::time::timeout(Duration::from_millis(100), sender.ready()).await,
                    Ok(Ok(()))
                )
            {
                return Ok(sender);
            }
        }
        self.connection().await
    }

    fn release(&self, sender: SendRequest<Body>) {
        let mut idle = self.0.idle.lock().unwrap();
        if idle.len() < IDLE && !sender.is_closed() && self.active() {
            idle.push(sender);
        }
    }

    async fn proxy_http(
        &self,
        request: Request<Body>,
        prefix: &str,
        relative: &str,
        cancel: CancellationToken,
    ) -> Result<Response> {
        let path = match request.uri().query() {
            Some(query) => format!("/{relative}?{query}"),
            None => format!("/{relative}"),
        };
        let (mut parts, body) = request.into_parts();
        let websocket = parts
            .headers
            .get("upgrade")
            .is_some_and(|v| v.as_bytes().eq_ignore_ascii_case(b"websocket"));
        let upgrade = if websocket {
            Some(
                WebSocketUpgrade::from_request_parts(&mut parts, &())
                    .await
                    .map_err(|_| anyhow::anyhow!("Invalid WebSocket upgrade"))?,
            )
        } else {
            None
        };
        let mut headers = HeaderMap::new();
        for (name, value) in &parts.headers {
            if !blocked_request(name.as_str(), &parts.headers) {
                headers.append(name.clone(), value.clone());
            }
        }
        headers.insert("host", HeaderValue::from_static("localhost"));
        let send_body = !websocket && parts.method != "GET" && parts.method != "HEAD";
        if parts.headers.contains_key("origin") || send_body {
            headers.insert("origin", HeaderValue::from_static("http://localhost"));
        }
        if websocket {
            headers.insert("connection", HeaderValue::from_static("Upgrade"));
            headers.insert("upgrade", HeaderValue::from_static("websocket"));
        } else if send_body && let Some(length) = parts.headers.get("content-length") {
            headers.insert("content-length", length.clone());
        }
        let mut outgoing = Request::builder()
            .method(parts.method.clone())
            .uri(path)
            .body(if send_body { body } else { Body::empty() })?;
        *outgoing.headers_mut() = headers;
        let mut sender = if websocket {
            self.connection().await?
        } else {
            self.idle().await?
        };
        let response = tokio::select! {
            _ = cancel.cancelled() => bail!("Desktop page closed"),
            result = tokio::time::timeout(Duration::from_secs(30), async {
                sender.ready().await?;
                sender.send_request(outgoing).await
            }) => result.context("Desktop page timed out")?.context("Desktop page unavailable")?,
        };
        if let Some(mut upgrade) = upgrade {
            ensure!(
                response.status() == StatusCode::SWITCHING_PROTOCOLS,
                "Desktop rejected WebSocket"
            );
            let key = parts
                .headers
                .get("sec-websocket-key")
                .context("Missing WebSocket key")?;
            ensure!(
                response
                    .headers()
                    .get("sec-websocket-accept")
                    .is_some_and(|v| v.as_bytes() == derive_accept_key(key.as_bytes()).as_bytes()),
                "Invalid desktop WebSocket handshake"
            );
            if let Some(protocol) = response.headers().get("sec-websocket-protocol") {
                let protocol = protocol.to_str()?;
                ensure!(
                    parts
                        .headers
                        .get("sec-websocket-protocol")
                        .and_then(|v| v.to_str().ok())
                        .is_some_and(|v| v.split(',').any(|v| v.trim() == protocol)),
                    "Invalid desktop WebSocket protocol"
                );
                upgrade = upgrade.protocols([protocol.to_owned()]);
            }
            let upgraded = hyper::upgrade::on(response).await?;
            let page = self.clone();
            return Ok(upgrade
                .on_upgrade(move |browser| async move {
                    let upstream = WebSocketStream::from_raw_socket(
                        TokioIo::new(upgraded),
                        Role::Client,
                        None,
                    )
                    .await;
                    splice(browser, upstream, cancel, move || page.active()).await;
                })
                .into_response());
        }
        let (head, incoming) = response.into_parts();
        // Intercept TailRemote WebRTC SDP answers for remote peers: bridge the
        // remote TailRTC UDP socket over Cranibox's authenticated iroh tunnel and
        // rewrite ICE candidates to the viewer's loopback UDP bridge port.
        let is_sdp_offer = parts.method == "POST"
            && head.status == StatusCode::OK
            && matches!(self.0.source, Source::Peer { .. })
            && (relative == "api/offer"
                || (relative.starts_with("api/sessions/") && relative.ends_with("/audio")));
        if is_sdp_offer {
            let raw = axum::body::to_bytes(Body::new(incoming), 256 * 1024)
                .await
                .context("Read TailRemote SDP answer")?;
            let final_bytes = if let Ok(mut json) = serde_json::from_slice::<Value>(&raw)
                && let Some(sdp) = json.get("sdp").and_then(Value::as_str).map(str::to_owned)
                && let Some(remote_udp_port) =
                    cranibox_desktop::sdp_bridge::extract_host_udp_port(&sdp)
            {
                let existing = self
                    .0
                    .udp_bridges
                    .lock()
                    .unwrap()
                    .get(&remote_udp_port)
                    .copied();
                let local_udp_port = match existing {
                    Some(port) => Some(port),
                    None => match self.0.source.udp(remote_udp_port).await? {
                        Some(udp_stream) => {
                            let port = cranibox_desktop::sdp_bridge::spawn_viewer_udp_bridge(
                                udp_stream,
                                self.0.stop.child_token(),
                            )
                            .await?;
                            self.0
                                .udp_bridges
                                .lock()
                                .unwrap()
                                .insert(remote_udp_port, port);
                            Some(port)
                        }
                        None => None,
                    },
                };
                if let Some(local_udp_port) = local_udp_port {
                    json["sdp"] =
                        Value::String(cranibox_desktop::sdp_bridge::rewrite_sdp_candidate(
                            &sdp,
                            remote_udp_port,
                            local_udp_port,
                        ));
                    serde_json::to_vec(&json)?
                } else {
                    raw.to_vec()
                }
            } else {
                raw.to_vec()
            };
            self.release(sender);
            let mut output = Response::builder().status(head.status);
            for (name, value) in &head.headers {
                if blocked_response(name.as_str(), &head.headers) || name == "content-length" {
                    continue;
                }
                output = output.header(name, value);
            }
            output = output.header("content-length", final_bytes.len().to_string());
            return Ok(output.body(Body::from(final_bytes))?);
        }
        // Inject <base href="{prefix}"> into HTML entry pages so relative assets
        // (style.css, app.js, api/status) still resolve inside the gateway prefix
        // when opened or reloaded on sub-routes like `{prefix}display/<id>`.
        let is_html = head.status == StatusCode::OK
            && head
                .headers
                .get("content-type")
                .and_then(|v| v.to_str().ok())
                .is_some_and(|ct| ct.to_ascii_lowercase().starts_with("text/html"));
        if is_html && parts.method == "GET" {
            let raw = axum::body::to_bytes(Body::new(incoming), 512 * 1024)
                .await
                .context("Read desktop HTML page")?;
            let final_bytes = match std::str::from_utf8(&raw) {
                Ok(html) if !html.contains("<base ") => {
                    let tag = format!("<head>\n    <base href=\"{prefix}\" />");
                    if let Some(rewritten) = html
                        .find("<head>")
                        .map(|i| format!("{}{}{}", &html[..i], tag, &html[i + 6..]))
                    {
                        rewritten.into_bytes()
                    } else {
                        raw.to_vec()
                    }
                }
                _ => raw.to_vec(),
            };
            self.release(sender);
            let mut output = Response::builder().status(head.status);
            for (name, value) in &head.headers {
                if blocked_response(name.as_str(), &head.headers) || name == "content-length" {
                    continue;
                }
                output = output.header(name, value);
            }
            output = output.header("content-length", final_bytes.len().to_string());
            return Ok(output.body(Body::from(final_bytes))?);
        }
        let mut output = Response::builder().status(head.status);
        for (name, value) in &head.headers {
            if blocked_response(name.as_str(), &head.headers) {
                continue;
            }
            match value.to_str() {
                Ok(location)
                    if name == "location"
                        && location.starts_with('/')
                        && !location.starts_with("//") =>
                {
                    output = output.header(name, format!("{prefix}{}", &location[1..]));
                }
                _ => output = output.header(name, value),
            }
        }
        let lease = Lease(self.clone(), Some(sender));
        let page = self.clone();
        let mut body = Body::new(incoming).into_data_stream();
        let mut check = tokio::time::interval(Duration::from_secs(1));
        let stream = futures_util::stream::poll_fn(move |cx| {
            let _ = &lease;
            if cancel.is_cancelled() || (check.poll_tick(cx).is_ready() && !page.active()) {
                return std::task::Poll::Ready(None);
            }
            body.poll_next_unpin(cx)
        });
        Ok(output.body(Body::from_stream(stream))?)
    }
}

struct Lease(Page, Option<SendRequest<Body>>);
impl Drop for Lease {
    fn drop(&mut self) {
        if let Some(sender) = self.1.take() {
            self.0.release(sender);
        }
    }
}
