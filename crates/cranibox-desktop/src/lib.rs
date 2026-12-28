//! Desktop host lifecycle: source-embedded native TailRemote on supported platforms
//! (macOS, Windows, Linux Wayland) and Selkies fallback on other Linux environments.
pub mod clipboard;
pub mod sdp_bridge;
pub mod tailremote;
pub mod web_assets;

#[cfg(all(require_native_desktop, not(has_tailremote_native)))]
compile_error!("The release requires the native TailRemote host");
#[cfg(all(
    require_native_desktop,
    target_os = "linux",
    not(has_tailremote_portal)
))]
compile_error!("Linux releases require PipeWire and systemd portal support");

use agent_workspace_runtime::peers::config::{Config, Desktop, DesktopProtocol};
use anyhow::{Context, Result, ensure};
use serde::{Deserialize, Serialize};
use serde_json::{Value, json};
use std::{
    net::{Ipv4Addr, Ipv6Addr, SocketAddr},
    path::{Path, PathBuf},
    sync::{Arc, Mutex},
    time::Duration,
};
use tokio::sync::{mpsc, oneshot};
use tokio_util::sync::CancellationToken;

pub const WINDOWS_SERVICE_ENV: &str = "CRANIBOX_WINDOWS_SERVICE";
pub const SERVICE_PRIVATE_DIR: &str = "service-private";
pub const DESKTOP_HOST_RECORD: &str = "desktop-host.json";
pub const DESKTOP_HOST_KEY_FILE: &str = "desktop-host.key";

#[derive(Clone, Debug, Deserialize, Serialize, PartialEq, Eq)]
pub struct ConsoleHostRecord {
    pub port: u16,
    pub pid: u32,
    pub session_id: u32,
    pub internal_key: String,
}

/// True when the node runs inside the Windows Session 0 SCM service, which supervises
/// an out-of-process TailRemote console desktop host in the active console session.
pub fn windows_service_mode() -> bool {
    cfg!(windows) && std::env::var_os(WINDOWS_SERVICE_ENV).is_some()
}

pub fn console_host_record_path(state_dir: &Path) -> PathBuf {
    state_dir
        .join(SERVICE_PRIVATE_DIR)
        .join(DESKTOP_HOST_RECORD)
}

pub fn console_host_key_path(state_dir: &Path) -> PathBuf {
    state_dir
        .join(SERVICE_PRIVATE_DIR)
        .join(DESKTOP_HOST_KEY_FILE)
}

pub fn read_console_host(state_dir: &Path) -> Option<ConsoleHostRecord> {
    let bytes = std::fs::read(console_host_record_path(state_dir)).ok()?;
    let record: ConsoleHostRecord = serde_json::from_slice(&bytes).ok()?;
    (record.port > 0 && !record.internal_key.is_empty()).then_some(record)
}

/// A session switch can replace the console host without restarting the node.
pub fn console_host_addr(state_dir: &Path) -> Option<SocketAddr> {
    read_console_host(state_dir).map(|record| SocketAddr::from((Ipv4Addr::LOCALHOST, record.port)))
}

/// Resolve the live loopback HTTP address of the Windows console desktop host child,
/// retrying briefly if a session switch is in progress.
pub async fn resolve_service_tailremote_addr(state_dir: &Path) -> Option<SocketAddr> {
    for attempt in 0..15 {
        if let Some(addr) = console_host_addr(state_dir)
            && check_tailremote(addr).await.is_ok()
        {
            return Some(addr);
        }
        if attempt + 1 < 15 {
            tokio::time::sleep(Duration::from_millis(200)).await;
        }
    }
    None
}

/// Verify via the authenticated internal loopback route that `udp_port` belongs to an
/// active TailRTC WebRTC session in the supervised Windows console desktop host child.
pub async fn verify_service_udp_port(state_dir: &Path, udp_port: u16) -> bool {
    use tokio::io::{AsyncReadExt, AsyncWriteExt};
    if udp_port == 0 {
        return false;
    }
    let Some(record) = read_console_host(state_dir) else {
        return false;
    };
    let addr = SocketAddr::from((Ipv4Addr::LOCALHOST, record.port));
    let Ok(Ok(mut tcp)) =
        tokio::time::timeout(Duration::from_secs(2), tokio::net::TcpStream::connect(addr)).await
    else {
        return false;
    };
    let req = format!(
        "GET /api/internal/udp-port?port={udp_port} HTTP/1.1\r\nHost: 127.0.0.1:{}\r\nX-CraniBox-Internal-Key: {}\r\nConnection: close\r\n\r\n",
        record.port, record.internal_key
    );
    if tokio::time::timeout(Duration::from_secs(2), tcp.write_all(req.as_bytes()))
        .await
        .is_err()
    {
        return false;
    }
    let mut buf = [0u8; 256];
    let Ok(Ok(n)) = tokio::time::timeout(Duration::from_secs(2), tcp.read(&mut buf)).await else {
        return false;
    };
    let head = String::from_utf8_lossy(&buf[..n]);
    head.starts_with("HTTP/1.1 200") || head.starts_with("HTTP/1.0 200")
}

#[derive(Clone, Copy, Debug, Default, Deserialize, Serialize, PartialEq, Eq)]
#[serde(rename_all = "snake_case")]
pub enum Provider {
    #[default]
    Tailremote,
    Selkies,
}

impl Provider {
    /// True when this OS/desktop uses the embedded native TailRemote host.
    pub fn tailremote_supported() -> bool {
        if !tailremote::compiled_in() {
            return false;
        }
        if cfg!(any(target_os = "macos", target_os = "windows")) {
            return true;
        }
        if cfg!(target_os = "linux") {
            let desktop = format!(
                "{}:{}",
                std::env::var("XDG_CURRENT_DESKTOP").unwrap_or_default(),
                std::env::var("XDG_SESSION_DESKTOP").unwrap_or_default()
            )
            .to_ascii_lowercase();
            let has_hypr = std::env::var_os("HYPRLAND_INSTANCE_SIGNATURE")
                .is_some_and(|v| !v.is_empty())
                || desktop.contains("hyprland");
            let has_sway = std::env::var_os("SWAYSOCK").is_some_and(|s| Path::new(&s).exists());
            if has_hypr || has_sway {
                return true;
            }
            // A portal session needs the compositor and its user bus. A background
            // service outside that session can still forward the Selkies desktop.
            return cfg!(has_tailremote_portal)
                && desktop
                    .split(':')
                    .any(|name| matches!(name, "kde" | "plasma" | "gnome"))
                && std::env::var("XDG_SESSION_TYPE").is_ok_and(|v| v == "wayland")
                && std::env::var_os("DBUS_SESSION_BUS_ADDRESS").is_some_and(|v| !v.is_empty())
                && std::env::var_os("XDG_RUNTIME_DIR").is_some_and(|runtime| {
                    let display =
                        std::env::var_os("WAYLAND_DISPLAY").unwrap_or_else(|| "wayland-0".into());
                    !display.is_empty() && Path::new(&runtime).join(display).exists()
                });
        }
        false
    }

    pub fn current() -> Self {
        if Self::tailremote_supported() {
            Self::Tailremote
        } else {
            Self::Selkies
        }
    }

    pub fn protocol(self) -> DesktopProtocol {
        match self {
            Self::Tailremote => DesktopProtocol::Tailremote,
            Self::Selkies => DesktopProtocol::Selkies,
        }
    }
}

#[derive(Deserialize)]
#[serde(tag = "operation", rename_all = "snake_case", deny_unknown_fields)]
pub enum Command {
    Status {},
    Discover {},
    Check {
        address: SocketAddr,
        #[serde(default)]
        protocol: DesktopProtocol,
    },
    Start {
        #[serde(default)]
        port: u16,
    },
    Stop {},
}

type Request = (Command, oneshot::Sender<Result<Value>>);

/// Shared handle to the running in-process TailRemote engine (if started).
#[derive(Clone, Default)]
pub struct ActiveTailremote(Arc<Mutex<Option<Arc<tailremote::EmbeddedHost>>>>);

impl ActiveTailremote {
    pub fn has_udp_port(&self, port: u16) -> bool {
        self.0
            .lock()
            .unwrap()
            .as_ref()
            .is_some_and(|host| host.has_udp_port(port))
    }

    pub fn addr(&self) -> Option<SocketAddr> {
        self.0.lock().unwrap().as_ref().map(|host| host.addr())
    }

    fn set(
        &self,
        host: Option<Arc<tailremote::EmbeddedHost>>,
    ) -> Option<Arc<tailremote::EmbeddedHost>> {
        std::mem::replace(&mut *self.0.lock().unwrap(), host)
    }
}

pub struct Service {
    requests: mpsc::Sender<Request>,
    active: ActiveTailremote,
    task: tokio::sync::Mutex<Option<tokio::task::JoinHandle<()>>>,
}

impl Service {
    pub fn start(path: PathBuf, stop: CancellationToken) -> Self {
        let (requests, incoming) = mpsc::channel(8);
        let active = ActiveTailremote::default();
        let task = tokio::spawn(Manager::new(path, active.clone()).run(incoming, stop));
        Self {
            requests,
            active,
            task: tokio::sync::Mutex::new(Some(task)),
        }
    }

    pub fn active_tailremote(&self) -> ActiveTailremote {
        self.active.clone()
    }

    pub async fn manage(&self, command: Command) -> Result<Value> {
        let (send, receive) = oneshot::channel();
        self.requests
            .try_send((command, send))
            .map_err(|_| anyhow::anyhow!("Desktop service is busy or stopping; retry shortly."))?;
        receive.await.context("Desktop service stopped")?
    }

    pub async fn shutdown(&self) {
        if let Some(task) = self.task.lock().await.take() {
            let _ = task.await;
        }
    }
}

struct Manager {
    peers: PathBuf,
    active: ActiveTailremote,
    error: Option<String>,
}

impl Manager {
    fn new(peers: PathBuf, active: ActiveTailremote) -> Self {
        Self {
            peers,
            active,
            error: None,
        }
    }

    async fn run(mut self, mut requests: mpsc::Receiver<Request>, stop: CancellationToken) {
        // Restore embedded TailRemote automatically if the node previously had it enabled.
        if Provider::current() == Provider::Tailremote
            && Config::read(&self.peers).is_ok_and(|c| {
                c.desktop
                    .is_some_and(|d| d.protocol == DesktopProtocol::Tailremote)
            })
            && let Err(err) = self.start_tailremote(0).await
        {
            self.error = Some(format!("{err:#}"));
        }
        loop {
            tokio::select! {
                biased;
                _ = stop.cancelled() => break,
                request = requests.recv() => {
                    let Some((command, reply)) = request else { break; };
                    tokio::select! {
                        _ = stop.cancelled() => break,
                        result = self.manage(command) => { let _ = reply.send(result); }
                    }
                }
            }
        }
        self.stop_tailremote().await;
    }

    fn state_dir(&self) -> PathBuf {
        self.peers
            .parent()
            .map(Path::to_path_buf)
            .unwrap_or_else(|| PathBuf::from("."))
    }

    fn enabled(&self) -> bool {
        Config::read(&self.peers).is_ok_and(|c| c.desktop.is_some())
    }

    fn status(&self) -> Value {
        let provider = Provider::current();
        let configured = Config::read(&self.peers).ok().and_then(|c| c.desktop);
        let running_addr = if windows_service_mode() {
            console_host_addr(&self.state_dir())
        } else {
            self.active.addr()
        };
        let running = running_addr.is_some();
        json!({
            "platform": std::env::consts::OS,
            "supported": true,
            "provider": provider,
            "installed": provider == Provider::Tailremote,
            "managed": provider == Provider::Tailremote,
            "enabled": self.enabled(),
            "running": running,
            "phase": if running { "running" } else if self.error.is_some() { "failed" } else { "stopped" },
            "port": running_addr.or_else(|| configured.as_ref().map(|d| d.address)).map(|a| a.port()).unwrap_or(if provider == Provider::Tailremote { 0 } else { 8082 }),
            "address": running_addr.or_else(|| configured.map(|d| d.address)),
            "error": self.error,
        })
    }

    async fn start_tailremote(&mut self, port: u16) -> Result<SocketAddr> {
        if windows_service_mode() {
            let state_dir = self.state_dir();
            let addr = resolve_service_tailremote_addr(&state_dir)
                .await
                .context("Windows console desktop host is not ready yet; retry shortly")?;
            self.error = None;
            Config::update(&self.peers, |config| {
                config.desktop = Some(Desktop {
                    address: addr,
                    protocol: DesktopProtocol::Tailremote,
                });
                config.desktop_epoch = config
                    .desktop_epoch
                    .checked_add(1)
                    .context("desktop generation exhausted")?;
                Ok(())
            })?;
            return Ok(addr);
        }
        if let Some(addr) = self.active.addr() {
            return Ok(addr);
        }
        let state_dir = self.state_dir();
        let host =
            tokio::task::spawn_blocking(move || tailremote::EmbeddedHost::start(port, &state_dir))
                .await
                .context("TailRemote startup worker panicked")??;
        let addr = host.addr();
        self.active.set(Some(Arc::new(host)));
        self.error = None;
        Config::update(&self.peers, |config| {
            config.desktop = Some(Desktop {
                address: addr,
                protocol: DesktopProtocol::Tailremote,
            });
            config.desktop_epoch = config
                .desktop_epoch
                .checked_add(1)
                .context("desktop generation exhausted")?;
            Ok(())
        })?;
        Ok(addr)
    }

    async fn stop_tailremote(&mut self) {
        if let Some(old) = self.active.set(None) {
            let _ = tokio::task::spawn_blocking(move || drop(old)).await;
        }
    }

    async fn manage(&mut self, command: Command) -> Result<Value> {
        match command {
            Command::Status {} => {}
            Command::Discover {} => {
                let current = Config::read(&self.peers)?.desktop;
                return Ok(discover(current).await);
            }
            Command::Check { address, protocol } => {
                Desktop { address, protocol }.validate()?;
                let result = match protocol {
                    DesktopProtocol::Selkies => {
                        agent_workspace_runtime::peers::desktop::selkies::check(address).await
                    }
                    DesktopProtocol::Tailremote => check_tailremote(address).await,
                };
                return Ok(json!({
                    "address": address,
                    "ready": result.is_ok(),
                    "error": result.err().map(|e| format!("{e:#}")),
                }));
            }
            Command::Start { port } => {
                ensure!(
                    Provider::current() == Provider::Tailremote,
                    "Embedded TailRemote is used on macOS, Windows, and Linux Wayland; connect to Selkies on this Linux desktop."
                );
                ensure!(
                    port == 0 || port >= 1024,
                    "Use port 0 (auto) or a port between 1024 and 65535."
                );
                if let Err(err) = self.start_tailremote(port).await {
                    self.error = Some(format!("{err:#}"));
                    return Err(err);
                }
            }
            Command::Stop {} => {
                self.stop_tailremote().await;
                self.error = None;
                Config::update(&self.peers, |config| {
                    config.desktop = None;
                    config.desktop_epoch = config
                        .desktop_epoch
                        .checked_add(1)
                        .context("desktop generation exhausted")?;
                    Ok(())
                })?;
            }
        }
        Ok(self.status())
    }
}

async fn check_tailremote(address: SocketAddr) -> Result<()> {
    let tcp = tokio::time::timeout(
        Duration::from_secs(3),
        tokio::net::TcpStream::connect(address),
    )
    .await
    .context("TailRemote health check timed out")?
    .context("TailRemote server is not reachable")?;
    drop(tcp);
    Ok(())
}

async fn discover(current: Option<Desktop>) -> Value {
    let mut candidates = Vec::new();
    let mut push = |desktop: Desktop| {
        if !candidates.contains(&desktop) {
            candidates.push(desktop);
        }
    };
    if let Some(desktop) = &current {
        push(desktop.clone());
    }
    if Provider::current() == Provider::Selkies {
        push(Desktop {
            address: SocketAddr::from((Ipv4Addr::LOCALHOST, 8082)),
            protocol: DesktopProtocol::Selkies,
        });
        push(Desktop {
            address: SocketAddr::from((Ipv6Addr::LOCALHOST, 8082)),
            protocol: DesktopProtocol::Selkies,
        });
    }

    let mut services = Vec::new();
    let mut failures = Vec::new();
    let checked = candidates.len();
    for desktop in candidates {
        let check = match desktop.protocol {
            DesktopProtocol::Selkies => {
                agent_workspace_runtime::peers::desktop::selkies::check(desktop.address).await
            }
            DesktopProtocol::Tailremote => check_tailremote(desktop.address).await,
        };
        match check {
            Ok(()) => services.push(json!({
                "address": desktop.address,
                "protocol": desktop.protocol,
                "configured": current.as_ref() == Some(&desktop),
            })),
            Err(error) => failures.push(json!({
                "address": desktop.address,
                "protocol": desktop.protocol,
                "error": format!("{error:#}"),
            })),
        }
    }
    json!({
        "services": services,
        "failures": failures,
        "checked": checked,
    })
}

#[cfg(all(test, has_tailremote_native))]
mod tests {
    use super::*;
    use tokio::io::{AsyncReadExt, AsyncWriteExt};

    #[tokio::test]
    async fn embedded_tailremote_starts_serves_status_and_stops() {
        if !Provider::tailremote_supported() {
            return;
        }
        let dir = tempfile::tempdir().unwrap();
        let peers = dir.path().join("peers.json");
        Config::update(&peers, |_| Ok(())).unwrap();
        let stop = CancellationToken::new();
        let service = Service::start(peers.clone(), stop.clone());

        let started = service.manage(Command::Start { port: 0 }).await.unwrap();
        assert_eq!(started["provider"], "tailremote");
        assert_eq!(started["running"], true);
        let addr: SocketAddr = started["address"].as_str().unwrap().parse().unwrap();
        assert!(addr.ip().is_loopback() && addr.port() > 0);
        assert!(!service.active_tailremote().has_udp_port(0));

        // Verify the in-process TailRemote HTTP server answers GET /api/status on loopback.
        let mut tcp = tokio::net::TcpStream::connect(addr).await.unwrap();
        let req = "GET /api/status HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
        tcp.write_all(req.as_bytes()).await.unwrap();
        let mut resp = String::new();
        tcp.read_to_string(&mut resp).await.unwrap();
        assert!(
            resp.starts_with("HTTP/1.1 200"),
            "unexpected HTTP status: {resp}"
        );
        assert!(
            resp.contains("\"platform\""),
            "expected JSON status body: {resp}"
        );

        let stopped = service.manage(Command::Stop {}).await.unwrap();
        assert_eq!(stopped["running"], false);
        stop.cancel();
        service.shutdown().await;
    }
}
