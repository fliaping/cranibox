//! Dedicated Windows console. No LocalNode, shell engine, public API, local
//! control socket, forwarding to other devices, or pairing listener at boot.
use super::*;
use agent_workspace_runtime::peers::{
    config::{DesktopProtocol, Permissions, Pinned},
    desktop::Stream,
    identity::{self, PublicIdentity},
};
use anyhow::ensure;
use cranibox_net::{
    Allowlist, IrohNode, Options, PairPurpose, addr, mesh,
    pair::{FlowState, Outcome as PairOutcome, PairHost, Pairing, Side},
};
use std::path::Path as FsPath;

struct Enrolment {
    path: PathBuf,
    identity: PublicIdentity,
}

#[async_trait::async_trait]
impl PairHost for Enrolment {
    fn identity(&self) -> Value {
        json!(self.identity)
    }
    fn verify(&self, peer: &Value, endpoint: &iroh::EndpointId) -> Result<(String, String)> {
        let peer: PublicIdentity = serde_json::from_value(peer.clone())?;
        peer.verify()?;
        ensure!(
            peer.signing_key == addr::hex_id(endpoint) && peer.node_id != self.identity.node_id,
            "Device identity mismatch"
        );
        Ok((
            peer.node_id.clone(),
            identity::pairing_code(&self.identity, &peer),
        ))
    }
    async fn apply(&self, outcome: PairOutcome) -> Result<()> {
        ensure!(
            outcome.side == Side::Inviter
                && outcome.purpose == PairPurpose::Guest
                && outcome.received.is_none(),
            "Expected a one-way viewer pairing"
        );
        let peer: PublicIdentity = serde_json::from_value(outcome.peer_identity)?;
        peer.verify()?;
        ensure!(
            peer.node_id == outcome.peer_node_id
                && peer.signing_key == addr::hex_id(&addr::endpoint_addr(&outcome.peer_addr)?.id),
            "Viewer mismatch"
        );
        let mut pin = Pinned::new(peer);
        pin.verified = true;
        let mut grant = Grant::issue(
            &outcome.issued.context("Missing viewer grant")?,
            Permissions {
                desktop: true,
                ..Default::default()
            },
        );
        grant.peer = Some(pin);
        Config::update(&self.path, |config| {
            ensure!(
                config.node_id == self.identity.node_id && config.grants.is_empty(),
                "Console already enrolled"
            );
            config.grants.insert(outcome.peer_node_id.clone(), grant);
            Ok(())
        })?;
        use crate::access::{Capability, Mode, Store};
        let store = Store::new(&self.path);
        store.initialize()?;
        store.change(
            &outcome.peer_node_id,
            BTreeMap::from([(Capability::Desktop, Mode::Allow)]),
        )
    }
}

async fn bind(path: &FsPath) -> Result<IrohNode> {
    let identity = Config::identity(path)?;
    IrohNode::bind(
        &identity.signing_seed(),
        Options {
            n0_fallback: true,
            lan: true,
            ..Default::default()
        },
    )
    .await
}

/// Run only in the local administrator's interactive installer, before SCM start.
pub async fn enrol(path: PathBuf) -> Result<()> {
    use std::io::IsTerminal;
    ensure!(
        std::io::stdin().is_terminal() && std::io::stdout().is_terminal(),
        "Interactive terminal required"
    );
    let config = Config::update(&path, |_| Ok(()))?;
    ensure!(config.grants.is_empty(), "Console already enrolled");
    let node = bind(&path).await?;
    let host = Enrolment {
        identity: Config::identity(&path)?.public().clone(),
        path,
    };
    let pairing = Pairing::new(node.clone(), config.node_id, Arc::new(host), None, None);
    let _ = node.online(Duration::from_secs(10)).await;
    let invitation = pairing.invite(PairPurpose::Guest, None)?;
    println!(
        "请在查看端 CraniBox 的添加设备页面粘贴下面的一次性邀请。15 分钟内有效，请勿转发。\n{}",
        invitation.link
    );
    let accept = tokio::spawn({
        let node = node.clone();
        let pairing = pairing.clone();
        async move {
            while let Some(incoming) = node.endpoint().accept().await {
                let pairing = pairing.clone();
                tokio::spawn(async move {
                    if let Ok(connection) = incoming.await
                        && connection.alpn() == cranibox_net::ALPN_PAIR
                    {
                        let _ = pairing.handle(connection).await;
                    }
                });
            }
        }
    });
    let flow = tokio::time::timeout(Duration::from_secs(900), async {
        loop {
            if let Some(flow) = pairing.flows().into_iter().next() {
                return flow;
            }
            tokio::time::sleep(Duration::from_millis(200)).await;
        }
    })
    .await
    .context("Invitation expired")?;
    println!(
        "请核对两端验证码 {}。配对设备将能查看和控制本机的 Windows 登录界面与登录后的桌面。仅在验证码一致且信任该设备时输入 ALLOW 并回车。",
        flow.sas
    );
    let mut response = String::new();
    std::io::stdin().read_line(&mut response)?;
    let result = pairing
        .confirm(&flow.flow_id, response.trim() == "ALLOW")
        .await?;
    accept.abort();
    node.close().await;
    ensure!(result == FlowState::Paired, "Pairing not completed");
    Ok(())
}

fn controller(config: &Config) -> Result<iroh::EndpointId> {
    ensure!(
        config.grants.len() == 1,
        "Exactly one console viewer required"
    );
    let (id, grant) = config.grants.first_key_value().unwrap();
    let pin = grant.peer.as_ref().context("Unpaired console")?;
    ensure!(
        grant.require_verified
            && pin.verified
            && id == &pin.identity.node_id
            && grant.permissions.desktop,
        "Invalid console grant"
    );
    pin.identity.verify()?;
    addr::parse_id(&pin.identity.signing_key)
}

pub async fn serve(path: PathBuf, stop: CancellationToken) -> Result<()> {
    let allowed = Allowlist::new([controller(&Config::read(&path)?)?]);
    let running = start_role(
        path.clone(),
        None,
        Arc::new(Semaphore::new(0)),
        stop.clone(),
    )
    .await?;
    let node = bind(&path).await?;
    node.start_lan(allowed.clone());
    // The local installer distinguishes SCM start from a successfully bound host.
    config::write_private(
        &path.with_file_name("console.ready"),
        std::process::id().to_string().as_bytes(),
        true,
    )?;
    accept(&node, allowed, running.mesh_router(), stop).await;
    let _ = std::fs::remove_file(path.with_file_name("console.ready"));
    node.close().await;
    running.shutdown().await
}

async fn accept(node: &IrohNode, allow: Allowlist, router: Router, stop: CancellationToken) {
    let mut connections = tokio::task::JoinSet::new();
    loop {
        tokio::select! {
            _ = stop.cancelled() => break,
            _ = connections.join_next(), if !connections.is_empty() => (),
            incoming = node.endpoint().accept() => {
                let Some(incoming) = incoming else {break};
                if connections.len() >= 32 {incoming.refuse(); continue;}
                let (allow, router, stop) = (allow.clone(), router.clone(),stop.clone());
                connections.spawn(async move {
                    let Ok(Ok(conn)) = tokio::time::timeout(Duration::from_secs(10),incoming.into_future()).await else {return};
                    if !allow.contains(&conn.remote_id()) || !matches!(conn.alpn(),cranibox_net::ALPN_PEER_FWD | cranibox_net::ALPN_PEER_HTTP) {return;}
                    // Even a paired local forward must prove its Noise credential.
                    let _ = mesh::serve_connection(conn,&allow,mesh::MeshTarget::Sealed(router),stop).await;
                });
            }
        }
    }
}

pub(super) async fn nodes(
    State(app): State<App>,
    Extension(caller): Extension<Caller>,
) -> Json<Value> {
    let name = format!(
        "{} · Windows Console",
        std::env::var("COMPUTERNAME").unwrap_or_else(|_| "CraniBox".into())
    );
    Json(
        json!({"nodes":[{"id":app.node,"name":name,"online":true,"os":"windows","arch":"x86_64","kind":"desktop",
            "desktop":caller.grant.permissions.desktop,"path":"direct",
            "exec":false,"terminal":false,"terminal_sessions":false,"projects":false,
            "computer":false,"browser":false,"messages":false,"activity":false,"spaces":false}]}),
    )
}

pub(super) fn check(
    app: &App,
    caller: Caller,
) -> Result<impl Fn() -> bool + Send + Sync + 'static> {
    let app = app.clone();
    let pinned = caller
        .grant
        .peer
        .as_ref()
        .context("Missing viewer pin")?
        .identity
        .clone();
    let valid = move || {
        !app.stop.is_cancelled()
            && !app.connections.is_cancelled()
            && Config::read(&app.path).is_ok_and(|c| {
                c.node_id == app.node
                    && c.grants.get(&caller.node).is_some_and(|g| {
                        g.require_verified
                            && g.usable()
                            && g.permissions.desktop
                            && g.peer
                                .as_ref()
                                .is_some_and(|pin| pin.identity.same_keys(&pinned))
                            && g.same_credential(&caller.grant)
                    })
            })
    };
    ensure!(valid(), "Console permission expired");
    Ok(valid)
}

pub(super) async fn page(app: &App, caller: Caller) -> Result<Stream> {
    let valid = check(app, caller)?;
    let permit = app.desktop_pages.clone().try_acquire_owned()?;
    let (local, remote) = tokio::io::duplex(128 * 1024);
    let stop = app.stop.clone();
    tokio::spawn(async move {
        let http = hyper::server::conn::http1::Builder::new();
        let service =
            hyper::service::service_fn(|req: hyper::Request<hyper::body::Incoming>| async move {
                Ok::<_, std::convert::Infallible>(viewer(req.map(Body::new)).await)
            });
        tokio::select! { _ = stop.cancelled()=>(), _ = http.serve_connection(hyper_util::rt::TokioIo::new(remote),service)=>() }
    });
    let mut stream = Stream::from_io(local, permit, valid);
    stream.page_protocol = Some(DesktopProtocol::Tailremote);
    Ok(stream)
}

async fn viewer(req: Request) -> Response {
    let path = req.uri().path().to_owned();
    let method = req.method().as_str().to_owned();
    if method == "GET" && !path.starts_with("/api/") {
        let name = if path == "/" || path.starts_with("/display/") {
            "index.html"
        } else {
            path.trim_start_matches('/')
        };
        let Some(asset) = cranibox_desktop::web_assets::bundled(name) else {
            return StatusCode::NOT_FOUND.into_response();
        };
        let mime = match name.rsplit('.').next().unwrap_or_default() {
            "js" => "text/javascript",
            "html" => "text/html; charset=utf-8",
            "css" => "text/css",
            "png" => "image/png",
            "svg" => "image/svg+xml",
            _ => "application/json",
        };
        return (
            [("Content-Type", mime), ("Cache-Control", "no-store")],
            asset,
        )
            .into_response();
    }
    if !allowed_route(&method, &path) {
        return StatusCode::NOT_FOUND.into_response();
    }
    let Ok(body) = axum::body::to_bytes(req.into_body(), 512 * 1024).await else {
        return StatusCode::PAYLOAD_TOO_LARGE.into_response();
    };
    match tokio::task::spawn_blocking(move || {
        cranibox_desktop::tailremote::console_api(&method, &path, &body)
    })
    .await
    {
        Ok(Some((code, data))) => (
            StatusCode::from_u16(code).unwrap_or(StatusCode::INTERNAL_SERVER_ERROR),
            [
                ("Content-Type", "application/json"),
                ("Cache-Control", "no-store"),
            ],
            data,
        )
            .into_response(),
        _ => StatusCode::SERVICE_UNAVAILABLE.into_response(),
    }
}
fn allowed_route(method: &str, path: &str) -> bool {
    match (method, path) {
        ("GET", "/api/status")
        | ("GET" | "POST", "/api/control-state")
        | ("POST", "/api/offer") => true,
        _ => {
            let Some(rest) = path.strip_prefix("/api/sessions/") else {
                return false;
            };
            let (id, action) = rest
                .split_once('/')
                .map_or((rest, None), |(id, a)| (id, Some(a)));
            !id.is_empty()
                && id.len() <= 128
                && id.bytes().all(|c| c.is_ascii_hexdigit() || c == b'-')
                && matches!(
                    (method, action),
                    ("DELETE", None)
                        | ("GET", Some("stats"))
                        | ("POST", Some("stream" | "display"))
                )
        }
    }
}

#[cfg(test)]
mod tests;
