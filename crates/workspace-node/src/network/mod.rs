//! Device network configuration: iroh P2P settings and optional embedded relay.
use crate::peer::NetworkEndpoint;
use agent_workspace_runtime::{config as secrets, peers::config::Config};
use anyhow::{Context, Result, ensure};
use serde::{Deserialize, Serialize};
use serde_json::{Value, json};
use std::{
    net::SocketAddr,
    path::{Path, PathBuf},
};
use tokio::{
    sync::{mpsc, oneshot},
    task::JoinHandle,
};
use tokio_util::sync::CancellationToken;

#[derive(Deserialize)]
#[serde(tag = "operation", rename_all = "snake_case", deny_unknown_fields)]
pub enum Command {
    Status {},
    /// This device's embedded relay; applied at the next start.
    RelaySettings {
        enabled: bool,
        public_url: String,
        listen: SocketAddr,
    },
    /// Own relays, the public n0 fallback and LAN discovery; applied at the next start.
    IrohSettings {
        lan: bool,
        relays: Vec<String>,
        n0_fallback: bool,
    },
}

#[derive(Clone, Deserialize, Serialize)]
struct Spec {
    #[serde(default = "default_version")]
    version: u8,
    /// C5 iroh section (`cranibox_contracts::config::IROH_SECTION`).
    #[serde(default, skip_serializing_if = "Option::is_none")]
    iroh: Option<cranibox_contracts::config::IrohConfig>,
    /// GUI configuration for this device's own relay, applied at node startup.
    #[serde(default, skip_serializing_if = "Option::is_none")]
    relay: Option<crate::web::relay::Settings>,
}

fn default_version() -> u8 {
    1
}

impl Default for Spec {
    fn default() -> Self {
        Self {
            version: 1,
            iroh: None,
            relay: None,
        }
    }
}

impl Spec {
    fn read(path: &Path) -> Result<Self> {
        if !path.try_exists()? {
            return Ok(Self::default());
        }
        let bytes = secrets::read_bounded(path, 64 * 1024)?;
        let spec: Self = serde_json::from_slice(&bytes)
            .context("Invalid networks.json; restore it before changing network settings.")?;
        ensure!(spec.version == 1, "Unsupported networks.json version.");
        if let Some(relay) = &spec.relay {
            relay.clone().validated()?;
        }
        Ok(spec)
    }

    fn write(&self, path: &Path) -> Result<()> {
        let mut bytes = serde_json::to_vec_pretty(self)?;
        bytes.push(b'\n');
        secrets::write_private(path, &bytes, true)
    }
}

/// Read the complete network document so invalid state is never silently overwritten.
pub(crate) fn relay_settings(peers: &Path) -> Result<Option<crate::web::relay::Settings>> {
    Ok(Spec::read(&peers.with_file_name("networks.json"))?.relay)
}

type Request = (Command, oneshot::Sender<Result<Value>>);

pub struct Service {
    requests: mpsc::Sender<Request>,
    task: tokio::sync::Mutex<Option<JoinHandle<()>>>,
}

impl Service {
    pub(crate) fn start(
        peers: PathBuf,
        _endpoint: NetworkEndpoint,
        stop: CancellationToken,
    ) -> Self {
        let (requests, incoming) = mpsc::channel(8);
        let task = tokio::spawn(Manager::new(peers).run(incoming, stop));
        Self {
            requests,
            task: tokio::sync::Mutex::new(Some(task)),
        }
    }

    pub async fn manage(&self, command: Command) -> Result<Value> {
        let (send, receive) = oneshot::channel();
        self.requests
            .try_send((command, send))
            .map_err(|_| anyhow::anyhow!("Network service is busy or stopping; retry shortly."))?;
        receive.await.context("Network service stopped")?
    }

    pub(crate) async fn shutdown(&self) {
        if let Some(task) = self.task.lock().await.take() {
            let _ = task.await;
        }
    }
}

struct Manager {
    peers: PathBuf,
    spec_path: PathBuf,
    spec: Spec,
    own_id: String,
    state_valid: bool,
}

impl Manager {
    fn new(peers: PathBuf) -> Self {
        Self {
            spec_path: peers.with_file_name("networks.json"),
            own_id: String::new(),
            peers,
            spec: Spec::default(),
            state_valid: true,
        }
    }

    async fn run(mut self, mut requests: mpsc::Receiver<Request>, stop: CancellationToken) {
        let loaded = (|| {
            self.spec = Spec::read(&self.spec_path)?;
            self.own_id = Config::read(&self.peers)?.node_id;
            Ok::<_, anyhow::Error>(())
        })();
        if loaded.is_err() {
            self.state_valid = false;
        }
        loop {
            tokio::select! {
                biased;
                _ = stop.cancelled() => break,
                request = requests.recv() => {
                    let Some((command, reply)) = request else { break; };
                    let result = self.manage(command);
                    let _ = reply.send(result);
                }
            }
        }
    }

    fn status(&self) -> Value {
        json!({
            "node_id": self.own_id,
            "iroh": self.iroh_status(),
        })
    }

    fn iroh_status(&self) -> Value {
        let settings = self.spec.iroh.clone().unwrap_or_default();
        let mut value = crate::peer::transport_iroh::relay_status(&self.peers);
        value["lan"] = json!(settings.lan);
        value["relays"] = json!(settings.relays);
        value["n0_fallback"] = json!(settings.n0_fallback);
        let running = &value["this_relay"];
        let enabled = running["enabled"].as_bool().unwrap_or(false);
        let saved = self
            .spec
            .relay
            .clone()
            .unwrap_or_else(|| crate::web::relay::Settings {
                enabled,
                public_url: running["public_url"].as_str().unwrap_or_default().into(),
                listen: running["listen"]
                    .as_str()
                    .and_then(|s| s.parse().ok())
                    .unwrap_or_else(|| crate::web::relay::Settings::default().listen),
            });
        let restart_required = self.spec.relay.is_some()
            && (saved.enabled != enabled
                || (saved.enabled
                    && (Some(saved.public_url.as_str()) != running["public_url"].as_str()
                        || Some(saved.listen)
                            != running["listen"]
                                .as_str()
                                .and_then(|value| value.parse().ok()))));
        value["this_relay"]["settings"] = json!(saved);
        value["this_relay"]["restart_required"] = json!(restart_required);
        value
    }

    fn manage(&mut self, command: Command) -> Result<Value> {
        match command {
            Command::Status {} => {}
            Command::RelaySettings {
                enabled,
                public_url,
                listen,
            } => {
                ensure!(
                    self.state_valid,
                    "Restore networks.json before changing relay settings."
                );
                let settings = crate::web::relay::Settings {
                    enabled,
                    public_url,
                    listen,
                }
                .validated()?;
                let mut saved = self.spec.clone();
                saved.relay = Some(settings);
                saved.write(&self.spec_path)?;
                self.spec = saved;
            }
            Command::IrohSettings {
                lan,
                relays,
                n0_fallback,
            } => {
                ensure!(
                    self.state_valid,
                    "Restore networks.json before changing network settings."
                );
                let relays = validate_relays(relays)?;
                ensure!(
                    n0_fallback || !relays.is_empty(),
                    "Keep the public relays or add your own: devices behind NAT need a relay."
                );
                let mut saved = self.spec.clone();
                let mut iroh = saved.iroh.clone().unwrap_or_default();
                (iroh.lan, iroh.relays, iroh.n0_fallback) = (lan, relays, n0_fallback);
                saved.iroh = Some(iroh);
                saved.write(&self.spec_path)?;
                self.spec = saved;
            }
        }
        Ok(self.status())
    }
}

/// `https://` relay origins (plain `http://` only on loopback), at most eight, deduplicated.
fn validate_relays(relays: Vec<String>) -> Result<Vec<String>> {
    let mut seen = Vec::new();
    for relay in relays {
        let relay = relay.trim().trim_end_matches('/').to_owned();
        if relay.is_empty() || seen.contains(&relay) {
            continue;
        }
        let url = url::Url::parse(&relay).context("Enter relay addresses as https:// URLs.")?;
        let loopback = url.host_str().is_some_and(|h| {
            h == "localhost"
                || h.trim_matches(['[', ']'])
                    .parse::<std::net::IpAddr>()
                    .is_ok_and(|ip| ip.is_loopback())
        });
        ensure!(
            (url.scheme() == "https" || (url.scheme() == "http" && loopback))
                && url.host_str().is_some()
                && url.username().is_empty()
                && url.password().is_none()
                && url.query().is_none()
                && url.fragment().is_none()
                && relay.len() <= 512,
            "Enter relay addresses as https:// URLs without credentials."
        );
        seen.push(relay);
    }
    ensure!(seen.len() <= 8, "Use at most 8 relays.");
    Ok(seen)
}
