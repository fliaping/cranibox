use super::*;
use agent_workspace_runtime::peers::{
    config::{Desktop, DesktopProtocol},
    desktop::{Event, MAX_CHUNK, Stream},
};

/// The configured desktop and a check that stays true while sharing and the grant last.
fn shared(
    app: &App,
    caller: Option<Caller>,
    direct: bool,
) -> Result<(Desktop, impl Fn() -> bool + Send + Sync + 'static)> {
    let configuration = Config::read(&app.path)?;
    anyhow::ensure!(
        configuration.node_id == app.node && !app.stop.is_cancelled(),
        "local node identity changed or stopping"
    );
    let epoch = configuration.desktop_epoch;
    let desktop = configuration
        .desktop
        .context("configure a local desktop server before sharing this desktop")?;
    desktop.validate()?;
    let app = app.clone();
    let configured = desktop.clone();
    let valid = move || {
        !app.stop.is_cancelled()
            && (!direct || !app.connections.is_cancelled())
            && Config::read(&app.path).is_ok_and(|config| {
                config.node_id == app.node
                    && config.desktop_epoch == epoch
                    && config.desktop.as_ref() == Some(&configured)
                    && caller.as_ref().is_none_or(|caller| {
                        config.grants.get(&caller.node).is_some_and(|grant| {
                            grant.permissions.desktop && grant.same_credential(&caller.grant)
                        })
                    })
            })
    };
    anyhow::ensure!(valid(), "desktop access not granted or sharing stopped");
    Ok((desktop, valid))
}

pub(super) async fn open(app: &App, caller: Option<Caller>, direct: bool) -> Result<Stream> {
    let (desktop, valid) = shared(app, caller, direct)?;
    let permit = app
        .desktops
        .clone()
        .try_acquire_owned()
        .context("desktop already has an active controller; disconnect it first")?;
    let address = desktop.address;
    if desktop.protocol == DesktopProtocol::Selkies {
        return agent_workspace_runtime::peers::desktop::selkies::connect(address, permit, valid)
            .await;
    }
    anyhow::bail!("Open TailRemote desktops through the desktop page tunnel")
}

// A reconnect can briefly overlap a viewer releasing its HTTP and media
// channels. Wait for one slot without replaying any request or WebRTC offer.
async fn desktop_slot(app: &App) -> Result<tokio::sync::OwnedSemaphorePermit> {
    tokio::time::timeout(
        Duration::from_secs(2),
        app.desktop_pages.clone().acquire_owned(),
    )
    .await
    .context("too many desktop connections")?
    .context("desktop sharing stopped")
}

/// One plain TCP connection to the shared desktop web server (TailRemote or Selkies),
/// which serves its own web page, API and signaling/stream on that port.
pub(super) async fn page(app: &App, caller: Option<Caller>, direct: bool) -> Result<Stream> {
    let permit = desktop_slot(app).await?;
    let (desktop, valid) = shared(app, caller, direct)?;
    let label = match desktop.protocol {
        DesktopProtocol::Tailremote => "local TailRemote server is unavailable",
        DesktopProtocol::Selkies => "local Selkies server is unavailable",
    };
    let target_address = if desktop.protocol == DesktopProtocol::Tailremote
        && cranibox_desktop::windows_service_mode()
    {
        let state_dir = app.path.parent().unwrap_or(std::path::Path::new("."));
        cranibox_desktop::resolve_service_tailremote_addr(state_dir)
            .await
            .unwrap_or(desktop.address)
    } else {
        desktop.address
    };
    let tcp = tokio::time::timeout(
        Duration::from_secs(5),
        tokio::net::TcpStream::connect(target_address),
    )
    .await
    .context("The local desktop provider did not accept a connection within 5 seconds")?
    .context(label)?;
    tcp.set_nodelay(true)?;
    let mut stream = Stream::from_tcp(tcp, permit, valid);
    stream.page_protocol = Some(desktop.protocol);
    Ok(stream)
}

/// One message-framed UDP tunnel to an active in-process TailRemote WebRTC session port.
pub(super) async fn udp(
    app: &App,
    caller: Option<Caller>,
    direct: bool,
    port: u16,
) -> Result<Stream> {
    let permit = desktop_slot(app).await?;
    let (desktop, valid) = shared(app, caller, direct)?;
    anyhow::ensure!(
        desktop.protocol == DesktopProtocol::Tailremote,
        "UDP tunneling requires TailRemote desktop sharing"
    );
    let udp_allowed = cranibox_desktop::tailremote::is_active_local_port(port)
        || (cranibox_desktop::windows_service_mode()
            && cranibox_desktop::verify_service_udp_port(
                app.path.parent().unwrap_or(std::path::Path::new(".")),
                port,
            )
            .await);
    anyhow::ensure!(
        udp_allowed,
        "UDP port is not owned by an active TailRemote session"
    );
    let socket = tokio::net::UdpSocket::bind((std::net::Ipv4Addr::LOCALHOST, 0))
        .await
        .context("bind local TailRemote UDP bridge socket")?;
    socket
        .connect((std::net::Ipv4Addr::LOCALHOST, port))
        .await
        .context("connect local TailRemote UDP session")?;
    Ok(Stream::from_udp(socket, permit, valid))
}

#[derive(serde::Deserialize)]
pub(super) struct UdpQuery {
    port: u16,
}

pub(super) async fn upgrade(
    State(app): State<App>,
    Extension(caller): Extension<Caller>,
    Path(node): Path<String>,
    secret: Option<Extension<crate::peer::secure_ws::StreamSecret>>,
    ws: WebSocketUpgrade,
    Extension(access_key): Extension<access::AccessKey>,
) -> Result<Response<Body>, Failure> {
    relay(app, caller, node, secret, ws, RelayMode::Ws, access_key).await
}
pub(super) async fn page_upgrade(
    State(app): State<App>,
    Extension(caller): Extension<Caller>,
    Path(node): Path<String>,
    secret: Option<Extension<crate::peer::secure_ws::StreamSecret>>,
    ws: WebSocketUpgrade,
    Extension(access_key): Extension<access::AccessKey>,
) -> Result<Response<Body>, Failure> {
    relay(app, caller, node, secret, ws, RelayMode::Page, access_key).await
}
pub(super) async fn udp_upgrade(
    State(app): State<App>,
    Extension(caller): Extension<Caller>,
    Path(node): Path<String>,
    axum::extract::Query(query): axum::extract::Query<UdpQuery>,
    secret: Option<Extension<crate::peer::secure_ws::StreamSecret>>,
    ws: WebSocketUpgrade,
    Extension(access_key): Extension<access::AccessKey>,
) -> Result<Response<Body>, Failure> {
    relay(
        app,
        caller,
        node,
        secret,
        ws,
        RelayMode::Udp(query.port),
        access_key,
    )
    .await
}

enum RelayMode {
    Ws,
    Page,
    Udp(u16),
}

async fn relay(
    app: App,
    caller: Caller,
    node: String,
    secret: Option<Extension<crate::peer::secure_ws::StreamSecret>>,
    ws: WebSocketUpgrade,
    mode: RelayMode,
    access_key: access::AccessKey,
) -> Result<Response<Body>, Failure> {
    check_target(&app, &node)?;
    if !caller.grant.permissions.desktop {
        return Err(failure(
            StatusCode::FORBIDDEN,
            "desktop capability not granted by target node",
        ));
    }
    let access_session = access::begin(
        &app,
        &caller,
        crate::access::Capability::Desktop,
        &access_key,
    )?;
    let is_udp = matches!(mode, RelayMode::Udp(_));
    let opened = match mode {
        RelayMode::Page => page(&app, Some(caller), true).await,
        RelayMode::Ws => open(&app, Some(caller), true).await,
        RelayMode::Udp(port) => udp(&app, Some(caller), true, port).await,
    };
    let mut desktop = opened.map_err(|e| failure(StatusCode::CONFLICT, &e.to_string()))?;
    if !access_session.valid() {
        return Err(failure(StatusCode::FORBIDDEN, "desktop access expired"));
    }
    let margin = crate::peer::secure_ws::MARGIN;
    let protocol = desktop.page_protocol;
    let mut response = ws.max_message_size(MAX_CHUNK + margin).max_frame_size(MAX_CHUNK + margin).on_upgrade(move |socket| async move {
        let mut socket = crate::peer::secure_ws::SecureSocket::new(socket, secret.as_ref().map(|Extension(s)| s));
        let mut access_check = tokio::time::interval(Duration::from_millis(250));
        let run: Result<()> = async {
            loop {
                tokio::select! {
                    _ = access_check.tick() => if !access_session.valid() { break; },
                    event = desktop.output.recv() => match event {
                        Some(Event::Data(data)) => { tokio::time::timeout(Duration::from_secs(5), socket.send(Message::Binary(data.into()))).await??; }
                        _ => break,
                    },
                    message = socket.recv() => match message {
                        Some(Ok(Message::Binary(bytes))) => {
                            anyhow::ensure!(access_session.valid(), "access revoked");
                            if let Err(err) = desktop.send(bytes.to_vec())
                                && (!is_udp || desktop.output.is_closed()) {
                                    return Err(err);
                                }
                        }
                        Some(Ok(Message::Ping(data))) => { tokio::time::timeout(Duration::from_secs(5), socket.send(Message::Pong(data))).await??; }
                        Some(Ok(Message::Pong(_))) => {},
                        _ => break,
                    },
                }
            }
            Ok(())
        }.await;
        let _ = run;
        drop(desktop);
        let _ = tokio::time::timeout(Duration::from_secs(1), socket.send(Message::Close(None))).await;
    });
    if let Some(protocol) = protocol {
        let value = match protocol {
            DesktopProtocol::Tailremote => "tailremote",
            DesktopProtocol::Selkies => "selkies",
        };
        response.headers_mut().insert(
            "x-cranibox-desktop-protocol",
            axum::http::HeaderValue::from_static(value),
        );
    }
    Ok(response)
}

/// Whether this device is running the desktop app shell AND has at least one physical
/// (non-virtual) display connected, so it can act as an extended-display receiver.
pub(crate) async fn has_physical_display(peers: &std::path::Path) -> bool {
    let Ok(Some(shell)) = crate::web::http_shell::HttpShell::from_env() else {
        return false;
    };
    if let Ok(Ok(shell_status)) =
        tokio::time::timeout(Duration::from_millis(800), shell.call("status", json!({}))).await
        && shell_status["service"].as_bool() == Some(true)
        && shell_status["gui_attached"].as_bool() != Some(true)
    {
        return false;
    }
    let Ok(config) = Config::read(peers) else {
        return false;
    };
    let Some(desktop) = config.desktop else {
        return false;
    };
    if desktop.protocol != DesktopProtocol::Tailremote {
        return false;
    }
    let addr = if cranibox_desktop::windows_service_mode() {
        let state_dir = peers.parent().unwrap_or(std::path::Path::new("."));
        cranibox_desktop::resolve_service_tailremote_addr(state_dir)
            .await
            .unwrap_or(desktop.address)
    } else {
        desktop.address
    };
    let Ok(http) = reqwest::Client::builder()
        .no_proxy()
        .timeout(Duration::from_millis(800))
        .build()
    else {
        return false;
    };
    let Ok(resp) = http.get(format!("http://{addr}/api/status")).send().await else {
        return false;
    };
    let Ok(status) = resp.json::<Value>().await else {
        return false;
    };
    status["displays"].as_array().is_some_and(|arr| {
        arr.iter()
            .any(|d| d["isVirtual"].as_bool() != Some(true) && d["id"].as_str() != Some("WinDisc"))
    })
}

#[derive(serde::Deserialize)]
pub(super) struct ExtendRequest {
    #[serde(default)]
    action: Option<String>,
    #[serde(default)]
    display: Option<String>,
    #[serde(default)]
    host_name: Option<String>,
    #[serde(default)]
    fullscreen: bool,
}

/// Open or close an extended-display window on this device pointing back to the calling
/// owner device's virtual display (`?display=virtual&extend=1`).
pub(super) async fn extend(
    State(app): State<App>,
    Extension(caller): Extension<Caller>,
    encrypted: Option<Extension<Encrypted>>,
    Path(node): Path<String>,
    Json(req): Json<ExtendRequest>,
) -> Result<Json<Value>, Failure> {
    check_target(&app, &node)?;
    if encrypted.is_none() || !caller.grant.peer.as_ref().is_some_and(|p| p.verified) {
        return Err(failure(
            StatusCode::FORBIDDEN,
            "verified same-identity device required to extend display",
        ));
    }
    let shell = crate::web::http_shell::HttpShell::from_env()
        .map_err(|e| failure(StatusCode::INTERNAL_SERVER_ERROR, &format!("{e:#}")))?
        .ok_or_else(|| {
            failure(
                StatusCode::CONFLICT,
                "目标设备未运行 CraniBox 桌面应用，请先在目标设备上打开 CraniBox。",
            )
        })?;

    if req.action.as_deref() == Some("stop") {
        let _ = shell
            .call(
                "open_desktop",
                json!({
                    "node": caller.node,
                    "extend": true,
                    "close": true,
                }),
            )
            .await;
        return Ok(Json(json!({
            "closed": true,
            "host": caller.node,
        })));
    }
    if !has_physical_display(&app.path).await {
        return Err(failure(
            StatusCode::CONFLICT,
            "目标设备没有检测到物理屏幕，不支持作为扩展屏显示。",
        ));
    }

    let display = req
        .display
        .as_deref()
        .map(str::trim)
        .filter(|s| {
            !s.is_empty()
                && s.len() <= 64
                && s.bytes()
                    .all(|b| b.is_ascii_alphanumeric() || matches!(b, b'-' | b'_' | b'.'))
        })
        .unwrap_or("virtual")
        .to_owned();
    let host_label = req
        .host_name
        .as_deref()
        .map(str::trim)
        .filter(|s| !s.is_empty())
        .unwrap_or(&caller.node);
    let title = format!("扩展屏 · {host_label}");

    let source = crate::web::desktop_page::Source::Peer {
        peers: app.path.clone(),
        node: caller.node.clone(),
    };
    let page = crate::web::desktop_page::Page::open(source, String::new())
        .await
        .map_err(|e| {
            let msg = format!("{e:#}");
            if msg.contains("Open the CraniBox desktop app") {
                failure(
                    StatusCode::CONFLICT,
                    "目标设备当前仅运行后台服务，桌面应用未打开；请先在目标设备上打开 CraniBox 桌面应用。",
                )
            } else {
                failure(StatusCode::CONFLICT, &msg)
            }
        })?;
    let gateway = crate::web::page_gateway::shared_gateway()
        .await
        .map_err(|e| failure(StatusCode::INTERNAL_SERVER_ERROR, &format!("{e:#}")))?;
    let query = format!("display={display}&extend=1");
    let url = gateway
        .open_desktop_with_query(page, Some(query))
        .await
        .map_err(|e| failure(StatusCode::INTERNAL_SERVER_ERROR, &format!("{e:#}")))?;

    shell
        .call(
            "open_desktop",
            json!({
                "node": caller.node,
                "url": url,
                "extend": true,
                "title": title,
                "fullscreen": req.fullscreen,
            }),
        )
        .await
        .map_err(|e| {
            let msg = format!("{e:#}");
            if msg.contains("Open the CraniBox desktop app") {
                failure(
                    StatusCode::CONFLICT,
                    "目标设备当前仅运行后台服务，桌面应用未打开；请先在目标设备上打开 CraniBox 桌面应用。",
                )
            } else {
                failure(StatusCode::CONFLICT, &msg)
            }
        })?;

    Ok(Json(json!({
        "opened": true,
        "host": caller.node,
        "display": display,
    })))
}
