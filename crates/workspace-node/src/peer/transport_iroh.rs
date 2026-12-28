//! iroh default transport of a node (WS1, `docs/design/tasks/01-iroh-network.md`).
//!
//! Started next to the other network services. It binds one iroh endpoint with
//! the node's signing key, accepts `cranibox/peer-http/1` from paired keys and
//! hands every stream to this node's mesh listener, keeps one loopback forward
//! per paired peer (the first path of its route), and runs link pairing.
//!
//! Until the Phase 0 `mesh_router()` export and the `Authenticated` check in
//! `auth` exist (CONTRACT-REQUEST in the PR), streams are spliced to a
//! loopback `NetworkEndpoint` listener, so the existing bearer / Noise
//! credentials still run inside the QUIC channel.
use super::config::{Config, ConfigStamp, Endpoint, Grant, Inbound, Permissions, Pinned, Route};
use agent_workspace_runtime::{
    config as secrets,
    peers::{
        identity::{self, PublicIdentity},
        local_forward::Lease,
    },
};
use anyhow::{Context, Result, ensure};
use cranibox_contracts::{
    app::{PairAcceptReq, PairAccepted, PairConfirmReq, PairInvite, PairInviteReq},
    config::{IROH_SECTION, IrohConfig, NETWORK_FILE},
    net::{IrohAddr, PairPurpose},
};
use cranibox_net::{
    Allowlist, IrohNode, Options, addr,
    forward::Forward,
    mesh::{self, MeshTarget},
    pair::{FlowState, FlowView, Outcome, PairHost, Pairing, Side},
    relay::Relay,
};
use serde::{Deserialize, Serialize};
use serde_json::{Value, json};
use std::{
    collections::{BTreeMap, HashMap},
    path::{Path, PathBuf},
    sync::{Arc, Mutex, OnceLock},
    time::{Duration, Instant},
};
use tokio_util::sync::CancellationToken;

/// Peers learned from pairing (addresses and stable forward ports).
pub const LEARNED_FILE: &str = "iroh-peers.json";
/// Local control socket (0600) for the CLI and the App API back end.
pub const CONTROL_SOCKET: &str = "cranibox-net.sock";
const MAINTAIN_EVERY: Duration = Duration::from_secs(2);
const MIGRATE_RETRY: Duration = Duration::from_secs(600);

/// Hub-only settings handed over by `cranibox serve` before the local node starts.
#[derive(Clone)]
pub struct HubOptions {
    pub allow: Allowlist,
    pub relay: Option<Relay>,
    /// `--public-url`: own relay URL, ticket web links and the relay self-check.
    pub public_url: Option<String>,
    pub listen: Option<std::net::SocketAddr>,
}
static HUB: OnceLock<Mutex<Option<HubOptions>>> = OnceLock::new();
/// Called by `cranibox serve` before `LocalNode::start_with`.
pub fn configure_hub(options: HubOptions) {
    *HUB.get_or_init(Default::default).lock().unwrap() = Some(options);
}
fn hub_options() -> Option<HubOptions> {
    HUB.get().and_then(|h| h.lock().unwrap().clone())
}
/// Relays learned from pairings and this device's own relay, for the Network page.
pub(crate) fn relay_status(peers: &Path) -> Value {
    let hub = hub_options();
    json!({
        "learned_relays": Learned::read(peers).relays,
        "this_relay": {
            "enabled": hub.as_ref().is_some_and(|h| h.relay.is_some()),
            "public_url": hub.as_ref().and_then(|h| h.public_url.clone()),
            "listen": hub.and_then(|h| h.listen),
        },
    })
}

#[derive(Clone, Default, Serialize, Deserialize)]
#[serde(deny_unknown_fields)]
struct Learned {
    #[serde(default)]
    version: u32,
    /// Hub relays learned from tickets; used when `networks.json` sets none.
    #[serde(default)]
    relays: Vec<String>,
    #[serde(default)]
    peers: BTreeMap<String, LearnedPeer>,
}
#[derive(Clone, Serialize, Deserialize, PartialEq)]
#[serde(deny_unknown_fields)]
struct LearnedPeer {
    addr: IrohAddr,
    #[serde(default)]
    port: u16,
}
impl Learned {
    fn path(peers: &Path) -> PathBuf {
        peers.with_file_name(LEARNED_FILE)
    }
    fn read(peers: &Path) -> Self {
        std::fs::read(Self::path(peers))
            .ok()
            .and_then(|b| serde_json::from_slice(&b).ok())
            .unwrap_or_default()
    }
    fn write(&self, peers: &Path) -> Result<()> {
        let mut value = self.clone();
        value.version = 1;
        secrets::write_private(
            &Self::path(peers),
            &serde_json::to_vec_pretty(&value)?,
            true,
        )
    }
}

/// iroh settings: `networks.json` `"iroh"` section (C5), plus advanced env overrides.
fn iroh_config(peers: &Path) -> Result<IrohConfig> {
    let path = peers.with_file_name(NETWORK_FILE);
    let Ok(bytes) = std::fs::read(&path) else {
        return Ok(IrohConfig::default());
    };
    let value: Value = serde_json::from_slice(&bytes).context("invalid networks.json")?;
    match value.get(IROH_SECTION) {
        Some(section) => serde_json::from_value(section.clone()).context("invalid iroh settings"),
        None => Ok(IrohConfig::default()),
    }
}

fn lock_path(peers: &Path, node: &str) -> Result<PathBuf> {
    ensure!(
        agent_workspace_runtime::protocol::valid_node_id(node),
        "invalid node ID"
    );
    let parent = peers
        .parent()
        .filter(|p| !p.as_os_str().is_empty())
        .unwrap_or(Path::new("."));
    Ok(std::fs::canonicalize(parent)?.join(format!(".iroh-{node}.lock")))
}
fn token_path(peers: &Path, node: &str) -> Result<PathBuf> {
    let parent = peers
        .parent()
        .filter(|p| !p.as_os_str().is_empty())
        .unwrap_or(Path::new("."));
    Ok(std::fs::canonicalize(parent)?.join(format!("iroh-{node}.token")))
}
fn endpoint_of(identity: &PublicIdentity) -> Option<iroh::EndpointId> {
    addr::parse_id(&identity.signing_key).ok()
}

/// Node ids of the owner's devices (the roster), this one included.
fn owner_nodes(peers: &Path) -> std::collections::HashSet<String> {
    agent_workspace_runtime::peers::roster::RosterStore::load(
        peers.with_file_name("models").join("roster.json"),
    )
    .ok()
    .and_then(|store| {
        use cranibox_contracts::roster::RosterView;
        store.current()
    })
    .map(|roster| roster.members.into_iter().map(|m| m.node_id).collect())
    .unwrap_or_default()
}

/// Hop policy: forward only between the owner's own devices, when allowed here.
fn hop_target(
    peers: &Path,
    requester: &iroh::EndpointId,
    target: &iroh::EndpointId,
) -> Option<iroh::EndpointAddr> {
    if !super::routing::Settings::load(peers).forward_for_devices {
        return None;
    }
    let owners = owner_nodes(peers);
    let config = Config::read(peers).ok()?;
    let requester_key = addr::hex_id(requester);
    let requester_node = config
        .grants
        .iter()
        .find(|(_, grant)| {
            grant
                .peer
                .as_ref()
                .is_some_and(|p| p.identity.signing_key.eq_ignore_ascii_case(&requester_key))
        })
        .map(|(node, _)| node)?;
    if !owners.contains(requester_node) {
        return None;
    }
    Learned::read(peers)
        .peers
        .iter()
        .filter(|(node, _)| owners.contains(*node) && *node != requester_node)
        .filter_map(|(_, entry)| addr::endpoint_addr(&entry.addr).ok())
        .find(|addr| addr.id == *target)
}

struct Shared {
    path: PathBuf,
    node: IrohNode,
    /// Learned hub relays are adopted at runtime unless relays were configured.
    adopt_learned: bool,
    forwards: tokio::sync::Mutex<HashMap<String, (Forward, Lease)>>,
    migrate_tried: Mutex<HashMap<String, Instant>>,
    config_cache: Mutex<Option<(ConfigStamp, Config)>>,
    hops: Mutex<HashMap<String, (String, u32)>>,
    direct_probes: Mutex<HashMap<String, super::routing::DirectProbe>>,
    /// Live addresses from verified owner probes supersede the pairing ticket in memory.
    direct_addrs: Mutex<HashMap<iroh::EndpointId, (Instant, Vec<std::net::SocketAddr>)>>,
}

impl Shared {
    /// Bind (or re-bind) the loopback forward of `node` and make it the route's first path.
    async fn ensure_forward(
        &self,
        node: &str,
        entry: &mut LearnedPeer,
        config: &Config,
    ) -> Result<bool> {
        let mut target = addr::endpoint_addr(&entry.addr)?;
        if let Some((seen, ips)) = self.direct_addrs.lock().unwrap().get(&target.id)
            && seen.elapsed() < Duration::from_millis(super::routing::FRESH_MS)
        {
            target
                .addrs
                .retain(|a| !matches!(a, iroh::TransportAddr::Ip(_)));
            target
                .addrs
                .extend(ips.iter().copied().map(iroh::TransportAddr::Ip));
        }
        let mut forwards = self.forwards.lock().await;
        let mut changed = false;
        if let Some((forward, _)) = forwards.get(node) {
            forward.update(target);
        } else {
            let forward = match Forward::bind(self.node.clone(), entry.port, target.clone()).await {
                Ok(forward) => forward,
                Err(_) if entry.port != 0 => Forward::bind(self.node.clone(), 0, target).await?,
                Err(error) => return Err(error),
            };
            let lease = Lease::acquire(&lock_path(&self.path, node)?)?;
            if entry.port != forward.address.port() {
                entry.port = forward.address.port();
                changed = true;
            }
            forwards.insert(node.to_owned(), (forward, lease));
        }
        drop(forwards);
        let url = format!("http://127.0.0.1:{}", entry.port);
        let iroh_addr = entry.addr.clone();
        let lock = lock_path(&self.path, node)?;
        let present = config.routes.get(node).is_some_and(|r| r.url == url);
        if !present {
            let path = self.path.clone();
            let node = node.to_owned();
            tokio::task::spawn_blocking(move || {
                Config::update(&path, |config| {
                    let Some(route) = config.routes.get_mut(&node) else {
                        return Ok(());
                    };
                    let mut endpoints: Vec<Endpoint> = route
                        .endpoints()
                        .into_iter()
                        .filter(|e| e.local_forward_lock.as_ref() != Some(&lock))
                        .collect();
                    endpoints.insert(
                        0,
                        Endpoint {
                            url,
                            allow_insecure: false,
                            local_forward_lock: Some(lock),
                            iroh: Some(iroh_addr),
                        },
                    );
                    endpoints.truncate(super::config::MAX_PATHS);
                    let first = endpoints.remove(0);
                    route.url = first.url;
                    route.allow_insecure = first.allow_insecure;
                    route.local_forward_lock = first.local_forward_lock;
                    route.alternatives = endpoints;
                    Ok(())
                })
            })
            .await??;
        }
        Ok(changed)
    }

    /// Pick, for each owner device, whether to go through another owner device
    /// ([`super::routing::choose`]) and point its forward there.
    async fn route(&self) {
        let owners = owner_nodes(&self.path);
        let settings = super::routing::Settings::load(&self.path);
        let forwards: Vec<(String, iroh::EndpointAddr, Option<iroh::EndpointAddr>)> = self
            .forwards
            .lock()
            .await
            .iter()
            .map(|(node, (forward, _))| (node.clone(), forward.target(), forward.via()))
            .collect();
        let mut direct = HashMap::new();
        for (node, target, _) in &forwards {
            direct.insert(node.clone(), self.node.pool_path(&target.id).await);
        }
        let rows = crate::app::paths::load(&self.path);
        let now = crate::app::paths::now();
        for (node, target, via) in &forwards {
            let previous = self.hops.lock().unwrap().get(node).cloned();
            let own = direct.get(node).cloned().flatten();
            let direct_ok = own
                .as_ref()
                .is_some_and(|p| p.kind == cranibox_net::PathKind::Direct);
            let (allow_hop, due) = {
                let mut probes = self.direct_probes.lock().unwrap();
                if direct_ok || !settings.use_devices || !owners.contains(node) {
                    probes.remove(node);
                    (false, false)
                } else {
                    let at = Instant::now();
                    let probe = probes
                        .entry(node.clone())
                        .or_insert_with(|| super::routing::DirectProbe::new(at));
                    (
                        previous.is_some() || probe.allow_hop(at, own.as_ref()),
                        probe.due(at),
                    )
                }
            };
            let choice = if !allow_hop {
                None
            } else {
                let candidates: Vec<_> = forwards
                    .iter()
                    .filter(|(other, _, _)| other != node && owners.contains(other))
                    .map(|(other, _, _)| super::routing::Candidate {
                        node: other.clone(),
                        to_via: direct.get(other).cloned().flatten(),
                        via_to_target: rows
                            .get(other)
                            .and_then(|row| row.get(node))
                            .filter(|m| now.saturating_sub(m.at) < super::routing::FRESH_MS)
                            .map(|m| m.path.clone()),
                    })
                    .collect();
                super::routing::choose(
                    own.as_ref(),
                    &candidates,
                    previous.as_ref().map(|(via, _)| via.as_str()),
                )
            };
            // Keep (re)trying the direct path while it is missing or a hop is in use, so
            // a hole punch or a recovered relay takes over again.
            if due {
                let (iroh, target) = (self.node.clone(), target.clone());
                tokio::spawn(async move {
                    let _ =
                        tokio::time::timeout(Duration::from_secs(20), iroh.probe_forward(&target))
                            .await;
                });
            }
            let hop_addr = choice.as_ref().and_then(|(through, _)| {
                forwards
                    .iter()
                    .find(|(other, _, _)| other == through)
                    .map(|(_, addr, _)| addr.clone())
            });
            if hop_addr != *via
                && let Some((forward, _)) = self.forwards.lock().await.get(node)
            {
                forward.set_via(hop_addr);
                match &choice {
                    Some((through, cost)) => {
                        eprintln!("iroh: reaching {node} through {through} (~{cost} ms)")
                    }
                    None => eprintln!("iroh: reaching {node} without a device hop"),
                }
            }
            match choice {
                Some(choice) => self.hops.lock().unwrap().insert(node.clone(), choice),
                None => self.hops.lock().unwrap().remove(node),
            };
        }
    }

    async fn drop_forward(&self, node: &str) {
        self.direct_probes.lock().unwrap().remove(node);
        self.hops.lock().unwrap().remove(node);
        if let Some((forward, lease)) = self.forwards.lock().await.remove(node) {
            self.node.drop_peer(&forward.target().id).await;
            drop(forward);
            drop(lease);
        }
    }

    /// One maintenance pass: allowlist, forwards, migration of existing routes.
    async fn maintain(&self, allow: &Allowlist) -> Result<()> {
        let config = {
            let mut cache = self.config_cache.lock().unwrap();
            Config::read_cached(&self.path, &mut cache)?
        };
        let mut ids = vec![self.node.id()];
        for grant in config.grants.values() {
            if let Some(id) = grant.peer.as_ref().and_then(|p| endpoint_of(&p.identity)) {
                ids.push(id);
            }
        }
        for route in config.routes.values() {
            if let Some(id) = route
                .target_identity
                .as_ref()
                .and_then(|p| endpoint_of(&p.identity))
            {
                ids.push(id);
            }
        }
        for removed in allow.set(ids) {
            self.direct_addrs.lock().unwrap().remove(&removed);
            self.node.drop_peer(&removed).await;
        }
        let mut learned = Learned::read(&self.path);
        let mut dirty = false;
        let nodes: Vec<String> = learned.peers.keys().cloned().collect();
        for node in nodes {
            let paired = config.routes.contains_key(&node) || config.grants.contains_key(&node);
            if !paired {
                self.drop_forward(&node).await;
                learned.peers.remove(&node);
                dirty = true;
                continue;
            }
            if !config.routes.contains_key(&node) {
                continue;
            }
            let entry = learned.peers.get_mut(&node).expect("listed");
            match self.ensure_forward(&node, entry, &config).await {
                Ok(changed) => dirty |= changed,
                Err(error) => eprintln!("iroh forward for {node}: {error:#}"),
            }
        }
        self.route().await;
        // Migration (opt-in, CRANIBOX_IROH_MIGRATE=1): a route with a pinned key whose
        // peer answers on iroh gets iroh first. Off by default because changing a
        // route changes its binding, which cancels queued messages and tasks to it.
        let migrate = std::env::var_os("CRANIBOX_IROH_MIGRATE").is_some();
        for (node, route) in config.routes.iter().filter(|_| migrate) {
            if learned.peers.contains_key(node) {
                continue;
            }
            let Some(id) = route
                .target_identity
                .as_ref()
                .and_then(|p| endpoint_of(&p.identity))
            else {
                continue;
            };
            {
                let mut tried = self.migrate_tried.lock().unwrap();
                if tried
                    .get(node)
                    .is_some_and(|at| at.elapsed() < MIGRATE_RETRY)
                {
                    continue;
                }
                tried.insert(node.clone(), Instant::now());
            }
            let mut target = iroh::EndpointAddr::new(id);
            for url in self.node.own_relays() {
                target = target.with_relay_url(url);
            }
            let probe =
                tokio::time::timeout(Duration::from_secs(8), self.node.peer_connection(&target))
                    .await;
            if matches!(probe, Ok(Ok(_))) {
                eprintln!("iroh: {node} answers on iroh; using it as the first path");
                learned.peers.insert(
                    node.clone(),
                    LearnedPeer {
                        addr: addr::iroh_addr(&target),
                        port: 0,
                    },
                );
                dirty = true;
            }
        }
        if dirty {
            learned.write(&self.path)?;
        }
        Ok(())
    }
}

/// Persists confirmed pairings into `peers.json` (grant and/or route).
struct Host {
    shared: Arc<Shared>,
    identity: PublicIdentity,
    allow: Allowlist,
}
fn owner_permissions() -> Permissions {
    Permissions {
        exec: true,
        terminals: true,
        projects: true,
        desktop: true,
        computer: true,
        browser: true,
        messages: true,
        activity: true,
        spaces: true,
        // Own devices share the model proxy and the account vault (WS6 still
        // checks roster membership).
        llm: true,
        vault: true,
    }
}
#[async_trait::async_trait]
impl PairHost for Host {
    fn identity(&self) -> Value {
        serde_json::to_value(&self.identity).expect("identity serializes")
    }
    fn verify(&self, peer: &Value, endpoint: &iroh::EndpointId) -> Result<(String, String)> {
        let peer: PublicIdentity =
            serde_json::from_value(peer.clone()).context("invalid device identity")?;
        peer.verify()?;
        ensure!(
            peer.signing_key == addr::hex_id(endpoint),
            "the device identity does not belong to the connected key"
        );
        ensure!(
            peer.node_id != self.identity.node_id,
            "cannot pair with itself"
        );
        Ok((
            peer.node_id.clone(),
            identity::pairing_code(&self.identity, &peer),
        ))
    }
    async fn apply(&self, outcome: Outcome) -> Result<()> {
        let path = self.shared.path.clone();
        let relation = cranibox_contracts::app::Relation::from_pairing(
            outcome.purpose,
            outcome.side == Side::Inviter,
        );
        let remembered = (path.clone(), outcome.peer_node_id.clone());
        tokio::task::spawn_blocking(move || {
            crate::app::known::update(&remembered.0, &remembered.1, |known| {
                known.relation = Some(relation)
            })
        })
        .await??;
        ensure_peer(
            &self.shared,
            &self.allow,
            serde_json::from_value(outcome.peer_identity.clone())?,
            outcome.peer_addr.clone(),
            outcome.issued.clone(),
            outcome.received.clone(),
            outcome.purpose,
            outcome.side == Side::Joiner,
        )
        .await?;
        // Owner devices share one identity: the joiner takes the inviter's roster and key.
        if outcome.side == Side::Joiner
            && let Some(bundle) = &outcome.identity
        {
            match crate::models::live(&path) {
                Some(models) => match models.join_identity(&outcome.peer_node_id, bundle) {
                    Ok(true) => {}
                    Ok(false) => eprintln!(
                        "pairing: kept this device's identity; it already includes other devices"
                    ),
                    Err(error) => eprintln!("pairing: could not join the identity: {error:#}"),
                },
                None => eprintln!("pairing: identity not joined, the model service is not running"),
            }
        }
        Ok(())
    }
    async fn member(&self) -> Option<Value> {
        let models = crate::models::live(&self.shared.path)?;
        serde_json::to_value(models.own_member()?).ok()
    }
    async fn bundle(&self, member: &Value, peer: &Value) -> Option<Value> {
        self.offer(member, peer, true).await
    }
    async fn prepare(&self, member: &Value, peer: &Value) -> Option<Value> {
        self.offer(member, peer, false).await
    }
    async fn commit(&self, bundle: &Value) -> Result<()> {
        crate::models::live(&self.shared.path)
            .context("the model service is not running")?
            .commit_invite(bundle)
    }
    async fn join(&self, inviter: &str, bundle: &Value) -> Result<bool> {
        let joined = crate::models::live(&self.shared.path)
            .context("the model service is not running")?
            .join_identity(inviter, bundle)?;
        if !joined {
            eprintln!("pairing: kept this device's identity; it already includes other devices");
        }
        Ok(joined)
    }
}
impl Host {
    /// The identity to offer the SAS-verified device on the other end; `commit` adds it
    /// to this identity at once (for joiners that do not confirm).
    async fn offer(&self, member: &Value, peer: &Value, commit: bool) -> Option<Value> {
        let models = crate::models::live(&self.shared.path)?;
        let member: cranibox_contracts::roster::RosterMember =
            serde_json::from_value(member.clone()).ok()?;
        let peer: PublicIdentity = serde_json::from_value(peer.clone()).ok()?;
        // The member must be the SAS-verified device on the other end.
        if member.node_id != peer.node_id
            || !member.signing_key.eq_ignore_ascii_case(&peer.signing_key)
        {
            eprintln!("pairing: the offered member does not match the paired device");
            return None;
        }
        let peer = serde_json::to_value(&peer).ok()?;
        let offered = if commit {
            models.invite_bundle(member, peer)
        } else {
            models.prepare_invite(member, peer)
        };
        match offered {
            Ok(bundle) => Some(bundle),
            Err(error) => {
                eprintln!("pairing: could not add the device to this identity: {error:#}");
                None
            }
        }
    }
}

type LiveTransport = (std::sync::Weak<Shared>, Allowlist);
fn live_transports() -> &'static Mutex<HashMap<PathBuf, LiveTransport>> {
    static LIVE: OnceLock<Mutex<HashMap<PathBuf, LiveTransport>>> = OnceLock::new();
    LIVE.get_or_init(Default::default)
}

/// Sent alongside the device's own authenticated response, never gossiped.
pub(crate) fn direct_addresses(peers: &Path) -> Option<Vec<String>> {
    let shared = live_transports().lock().unwrap().get(peers)?.0.upgrade()?;
    Some(shared.node.addr().direct)
}

/// Trust a fellow member of this device's owner roster: grant, route and iroh forward,
/// backed by the per-pair `secret` both members derive on their own.
pub async fn ensure_roster_peer(peers: &Path, identity: &Value, secret: String) -> Result<()> {
    let (shared, allow) = {
        let live = live_transports().lock().unwrap();
        let (shared, allow) = live.get(peers).context("iroh is not running")?;
        (
            shared.upgrade().context("iroh is not running")?,
            allow.clone(),
        )
    };
    let peer: PublicIdentity = serde_json::from_value(identity.clone())?;
    peer.verify()?;
    let learned = Learned::read(peers);
    let existing = learned.peers.get(&peer.node_id);
    let addr = IrohAddr {
        endpoint_id: peer.signing_key.clone(),
        relay_url: existing
            .and_then(|entry| entry.addr.relay_url.clone())
            .or_else(|| shared.node.own_relays().first().map(|u| u.to_string())),
        direct: existing
            .map(|entry| entry.addr.direct.clone())
            .unwrap_or_default(),
    };
    ensure_peer(
        &shared,
        &allow,
        peer,
        addr,
        Some(secret.clone()),
        Some(secret),
        PairPurpose::OwnerDevice,
        false,
    )
    .await
}

/// Persist trust in a peer device: its grant (when `issued`), its route and iroh forward
/// (when `received`), the allowlist and the learned address. Used by pairing and by
/// the owner roster, whose members trust each other without pairing separately.
#[allow(clippy::too_many_arguments)]
async fn ensure_peer(
    shared: &Arc<Shared>,
    allow: &Allowlist,
    peer: PublicIdentity,
    peer_addr: IrohAddr,
    issued: Option<String>,
    received: Option<String>,
    purpose: PairPurpose,
    adopt_relay: bool,
) -> Result<()> {
    let learned_peer_relay = peer_addr.relay_url.clone();
    let node = peer.node_id.clone();
    let path = shared.path.clone();
    let mut learned_peer = LearnedPeer {
        addr: peer_addr,
        port: 0,
    };
    // Route side: bind (or reuse) the forward first; the lease must be live before it is saved.
    let forward = if received.is_some() {
        let target = addr::endpoint_addr(&learned_peer.addr)?;
        let existing_port = {
            let forwards = shared.forwards.lock().await;
            forwards.get(&node).map(|(forward, _)| {
                forward.update(target.clone());
                forward.address.port()
            })
        };
        if let Some(port) = existing_port {
            learned_peer.port = port;
            None
        } else {
            let forward = Forward::bind(shared.node.clone(), 0, target).await?;
            let lease = Lease::acquire(&lock_path(&path, &node)?)?;
            learned_peer.port = forward.address.port();
            Some((forward, lease))
        }
    } else {
        None
    };
    let token = match &received {
        Some(secret) => {
            let file = token_path(&path, &node)?;
            secrets::write_private(&file, secret.as_bytes(), true)?;
            Some(file)
        }
        None => None,
    };
    let mut pinned = Pinned::new(peer.clone());
    // The owner compared the pairing code during this flow.
    pinned.verified = true;
    let lock = lock_path(&path, &node)?;
    let port = learned_peer.port;
    let update_path = path.clone();
    let update_node = node.clone();
    tokio::task::spawn_blocking(move || {
        Config::update(&update_path, |config| {
            if let Some(secret) = &issued {
                let permissions = match purpose {
                    PairPurpose::OwnerDevice => owner_permissions(),
                    PairPurpose::Guest => Permissions {
                        messages: true,
                        ..Permissions::default()
                    },
                    // What running tasks on a worker needs; screens, browsers, updates and
                    // models stay off until changed on the worker itself.
                    PairPurpose::Worker => Permissions {
                        messages: true,
                        exec: true,
                        terminals: true,
                        projects: true,
                        ..Permissions::default()
                    },
                };
                let mut grant = Grant::issue(secret, permissions);
                grant.peer = Some(pinned.clone());
                grant.inbound = match purpose {
                    // The controller's tasks are what the worker is for.
                    PairPurpose::OwnerDevice | PairPurpose::Worker => Inbound::Accept,
                    PairPurpose::Guest => Inbound::Hold,
                };
                config.grants.insert(update_node.clone(), grant);
            }
            if let Some(token_file) = token {
                let mut alternatives = Vec::new();
                if let Some(old) = config.routes.remove(&update_node) {
                    alternatives = old
                        .endpoints()
                        .into_iter()
                        .filter(|e| e.local_forward_lock.as_ref() != Some(&lock))
                        .take(super::config::MAX_PATHS - 1)
                        .collect();
                }
                config.routes.insert(
                    update_node.clone(),
                    Route {
                        url: format!("http://127.0.0.1:{port}"),
                        token_file,
                        allow_insecure: false,
                        local_forward_lock: Some(lock),
                        alternatives,
                        target_identity: Some(pinned),
                        config_path: None,
                    },
                );
            }
            Ok(())
        })
    })
    .await??;
    if let Some(id) = endpoint_of(&peer) {
        allow.insert(id);
    }
    if let Some(forward) = forward {
        shared.forwards.lock().await.insert(node.clone(), forward);
    }
    let mut learned = Learned::read(&path);
    learned.peers.insert(node, learned_peer);
    if adopt_relay
        && let Some(relay) = &learned_peer_relay
        && !relay.contains(".iroh.link")
        && !learned.relays.contains(relay)
    {
        learned.relays.insert(0, relay.clone());
        learned.relays.truncate(4);
        if shared.adopt_learned
            && let Err(error) = shared.node.adopt_relay(relay).await
        {
            eprintln!("iroh: cannot use relay {relay}: {error:#}");
        }
    }
    learned.write(&path)?;
    Ok(())
}

/// Running iroh transport; [`Handle`] is what the App API (WS7) calls.
pub struct Service {
    handle: Option<Handle>,
    stop: CancellationToken,
    tasks: Vec<tokio::task::JoinHandle<()>>,
    _listener: Option<super::server::NetworkListener>,
}

#[derive(Clone)]
pub struct Handle {
    shared: Arc<Shared>,
    pairing: Pairing,
    public_url: Option<String>,
    allow: Allowlist,
}

impl Service {
    /// `router` is the node's `Running::mesh_router()`; it serves ALPN
    /// `cranibox/peer-http/1` with `Authenticated`. `endpoint` serves forwards
    /// (`cranibox/peer-fwd/1`), which keep the route's bearer/Noise credential.
    pub(crate) async fn start(
        path: PathBuf,
        endpoint: super::server::NetworkEndpoint,
        router: axum::Router,
        stop: CancellationToken,
    ) -> Self {
        let stop = stop.child_token();
        match Self::try_start(path, endpoint, router, stop.clone()).await {
            Ok(service) => service,
            Err(error) => {
                eprintln!("iroh network disabled: {error:#}");
                Self {
                    handle: None,
                    stop,
                    tasks: Vec::new(),
                    _listener: None,
                }
            }
        }
    }

    async fn try_start(
        path: PathBuf,
        endpoint: super::server::NetworkEndpoint,
        router: axum::Router,
        stop: CancellationToken,
    ) -> Result<Self> {
        let config = iroh_config(&path)?;
        ensure!(config.enabled, "turned off in networks.json");
        let hub = hub_options();
        let learned = Learned::read(&path);
        let mut options = Options::from_config(&config);
        let mut adopt_learned = options.relays.is_empty();
        if options.relays.is_empty() {
            options.relays = learned.relays.clone();
        }
        if let Some(url) = hub.as_ref().and_then(|h| h.public_url.clone()).filter(|u| {
            u.starts_with("https://") && hub.as_ref().is_some_and(|h| h.relay.is_some())
        }) {
            options.relays.retain(|r| r != &url);
            options.relays.insert(0, url);
        }
        // Advanced / test overrides (never shown in the UI).
        options.relay_only = std::env::var_os("CRANIBOX_IROH_RELAY_ONLY").is_some();
        options.no_address_lookup = std::env::var_os("CRANIBOX_IROH_NO_LOOKUP").is_some();
        if let Some(file) = std::env::var_os("CRANIBOX_IROH_EXTRA_ROOT") {
            options
                .extra_roots
                .push(std::fs::read(file).context("read extra relay root")?);
        }
        if let Some(extra) = std::env::var_os("CRANIBOX_IROH_RELAYS") {
            adopt_learned = false;
            options.relays = extra
                .to_string_lossy()
                .split(',')
                .filter(|s| !s.is_empty())
                .map(str::to_owned)
                .collect();
        }
        let peers = Config::read(&path)?;
        let identity = Config::identity(&path)?;
        ensure!(
            identity.node_id() == peers.node_id,
            "node identity mismatch"
        );
        let node = IrohNode::bind(&identity.signing_seed(), options.clone()).await?;
        let listener = endpoint.listen("127.0.0.1:0".parse()?).await?;
        let forwarded = MeshTarget::Tcp(listener.address());
        let resolve_path = path.clone();
        let resolve: mesh::Resolve = Arc::new(move |id: &iroh::EndpointId| {
            let key = addr::hex_id(id);
            let config = Config::read(&resolve_path).ok()?;
            config
                .grants
                .iter()
                .find(|(_, grant)| {
                    grant
                        .peer
                        .as_ref()
                        .is_some_and(|p| p.identity.signing_key.eq_ignore_ascii_case(&key))
                })
                .map(|(node, _)| node.clone())
        });
        let target = MeshTarget::Router { router, resolve };
        let allow = hub
            .as_ref()
            .map_or_else(Allowlist::default, |h| h.allow.clone());
        allow.insert(node.id());
        // Local announcements are accepted only from the same trusted peers.
        node.start_lan(allow.clone());
        let shared = Arc::new(Shared {
            path: path.clone(),
            node: node.clone(),
            adopt_learned,
            forwards: Default::default(),
            migrate_tried: Default::default(),
            hops: Default::default(),
            direct_probes: Default::default(),
            direct_addrs: Default::default(),
            config_cache: Default::default(),
        });
        live_transports()
            .lock()
            .unwrap()
            .insert(path.clone(), (Arc::downgrade(&shared), allow.clone()));
        let host = Arc::new(Host {
            shared: shared.clone(),
            identity: identity.public().clone(),
            allow: allow.clone(),
        });
        let hub_relay = hub.as_ref().and_then(|h| h.relay.clone());
        let is_hub = hub_relay.is_some();
        let pairing = Pairing::new(
            node.clone(),
            peers.node_id.clone(),
            host,
            hub_relay,
            is_hub.then(|| node.addr()),
        );
        let handle = Handle {
            shared: shared.clone(),
            pairing: pairing.clone(),
            public_url: hub.as_ref().and_then(|h| h.public_url.clone()),
            allow: allow.clone(),
        };
        eprintln!(
            "iroh endpoint {} (node {}) relays: {}",
            node.id(),
            peers.node_id,
            if options.relays.is_empty() {
                "n0 public".to_owned()
            } else {
                format!(
                    "{:?}{}",
                    options.relays,
                    if options.n0_fallback {
                        " + n0 fallback"
                    } else {
                        ""
                    }
                )
            }
        );
        let mut tasks = Vec::new();
        let hop_path = path.clone();
        let hop: cranibox_net::hop::Policy = Arc::new(
            move |requester: &iroh::EndpointId, target: &iroh::EndpointId| {
                hop_target(&hop_path, requester, target)
            },
        );
        tasks.push(tokio::spawn(accept(
            node.clone(),
            allow.clone(),
            target,
            forwarded,
            pairing,
            hop,
            stop.clone(),
        )));
        let maintain_shared = shared.clone();
        let maintain_allow = allow.clone();
        let maintain_stop = stop.clone();
        tasks.push(tokio::spawn(async move {
            let mut interval = tokio::time::interval(MAINTAIN_EVERY);
            loop {
                tokio::select! { _ = maintain_stop.cancelled() => break, _ = interval.tick() => {} }
                if let Err(error) = maintain_shared.maintain(&maintain_allow).await {
                    eprintln!("iroh maintenance: {error:#}");
                }
            }
        }));
        #[cfg(unix)]
        match control::serve(
            path.with_file_name(CONTROL_SOCKET),
            handle.clone(),
            stop.clone(),
        ) {
            Ok(task) => tasks.push(task),
            Err(error) => eprintln!("iroh control socket: {error:#}"),
        }
        Ok(Self {
            handle: Some(handle),
            stop,
            tasks,
            _listener: Some(listener),
        })
    }

    pub fn handle(&self) -> Option<Handle> {
        self.handle.clone()
    }

    pub async fn shutdown(self) {
        self.stop.cancel();
        if let Some(handle) = &self.handle {
            handle.shared.forwards.lock().await.clear();
            handle.shared.node.close().await;
        }
        for task in self.tasks {
            let _ = task.await;
        }
        if let Some(listener) = self._listener {
            listener.shutdown().await;
        }
    }
}

async fn accept(
    node: IrohNode,
    allow: Allowlist,
    target: MeshTarget,
    forwarded: MeshTarget,
    pairing: Pairing,
    hop: cranibox_net::hop::Policy,
    stop: CancellationToken,
) {
    // Streams this device forwards for the owner's other devices, all together.
    let hop_slots = Arc::new(tokio::sync::Semaphore::new(256));
    let endpoint = node.endpoint().clone();
    loop {
        let incoming = tokio::select! {
            _ = stop.cancelled() => break,
            incoming = endpoint.accept() => incoming,
        };
        let Some(incoming) = incoming else { break };
        let allow = allow.clone();
        let target = target.clone();
        let forwarded = forwarded.clone();
        let pairing = pairing.clone();
        let stop = stop.clone();
        let (iroh, hop, hop_slots) = (node.clone(), hop.clone(), hop_slots.clone());
        tokio::spawn(async move {
            let Ok(conn) = incoming.await else { return };
            let result = if conn.alpn() == cranibox_net::ALPN_PAIR {
                pairing.handle(conn).await
            } else if conn.alpn() == cranibox_net::ALPN_PEER_HTTP {
                mesh::serve_connection(conn, &allow, target, stop).await
            } else if conn.alpn() == cranibox_net::ALPN_PEER_FWD {
                mesh::serve_connection(conn, &allow, forwarded, stop).await
            } else if conn.alpn() == cranibox_net::ALPN_PEER_HOP {
                cranibox_net::hop::serve_connection(conn, &allow, iroh, hop, hop_slots, stop).await
            } else {
                Ok(())
            };
            if let Err(error) = result {
                eprintln!("iroh: {error:#}");
            }
        });
    }
}

impl Handle {
    pub fn node_id(&self) -> String {
        self.shared.node.id().to_string()
    }
    /// `POST /api/v1/app/pair/invite` back end (C6).
    pub fn pair_invite(&self, req: PairInviteReq) -> Result<PairInvite> {
        let invitation = self.pairing.invite(
            req.purpose,
            self.public_url
                .as_deref()
                .filter(|u| u.starts_with("https://")),
        )?;
        Ok(PairInvite {
            link: invitation.link,
            web_link: invitation.web_link,
            qr_svg: invitation.qr_svg,
            expires_at: invitation.ticket.expires_at,
        })
    }
    /// `POST /api/v1/app/pair/accept` back end (C6).
    pub async fn pair_accept(&self, req: PairAcceptReq) -> Result<PairAccepted> {
        let flow = self.pairing.accept(&req.link).await?;
        Ok(PairAccepted {
            flow_id: flow.flow_id,
            sas: flow.sas,
            purpose: Some(flow.purpose),
        })
    }
    /// `cranibox peer pair doctor`: relays, UDP and the link, from this node's view.
    pub async fn pair_doctor(&self, link: Option<&str>) -> cranibox_net::diag::Report {
        cranibox_net::diag::doctor_node(&self.shared.node, self.pairing.node_id(), link).await
    }
    /// `POST /api/v1/app/pair/{flow}/confirm` back end (C6).
    pub async fn pair_confirm(&self, flow: &str, req: PairConfirmReq) -> Result<FlowState> {
        self.pairing.confirm(flow, req.matches).await
    }
    /// Pending and recent flows (pairing approval cards on the inviter).
    pub fn pair_flows(&self) -> Vec<FlowView> {
        self.pairing.flows()
    }
    /// Path of the live connection to a paired node, if one is open.
    pub(crate) fn observe_direct(&self, identity: &PublicIdentity, addresses: &Value) {
        let Some(id) = endpoint_of(identity) else {
            return;
        };
        let Some(ips) = super::routing::direct_candidates(addresses) else {
            return;
        };
        let mut cache = self.shared.direct_addrs.lock().unwrap();
        let changed = cache.get(&id).is_none_or(|(_, previous)| *previous != ips);
        cache.insert(id, (Instant::now(), ips));
        if changed {
            // The pairing addresses can be from another network or a previous UDP port.
            if let Some(probe) = self
                .shared
                .direct_probes
                .lock()
                .unwrap()
                .get_mut(&identity.node_id)
            {
                probe.addresses_changed();
            }
        }
    }
    pub async fn peer_path(&self, node: &str) -> Option<cranibox_contracts::net::PathInfo> {
        let id = self
            .shared
            .forwards
            .lock()
            .await
            .get(node)
            .map(|(forward, _)| forward.target().id)?;
        let own = self.shared.node.pool_path(&id).await;
        super::routing::effective_path(own, self.shared.hops.lock().unwrap().get(node))
    }
    pub async fn status(&self) -> Value {
        let targets: Vec<_> = self
            .shared
            .forwards
            .lock()
            .await
            .iter()
            .map(|(node, (forward, _))| (node.clone(), forward.address, forward.target().id))
            .collect();
        let mut peers = vec![];
        for (node, address, id) in targets {
            let path = self.shared.node.pool_path(&id).await;
            peers.push(json!({"node": node, "forward": address.to_string(), "path": path}));
        }
        let network = cranibox_net::diag::Network::of(&self.shared.node);
        json!({
            "endpoint_id": self.shared.node.id().to_string(),
            "addr": self.shared.node.addr(),
            "relays": self.shared.node.relays_connected(),
            "network": {
                "home_relay": network.home_relay(),
                "udp": network.udp,
                "holepunch_attempts": self.shared.node.endpoint().metrics().socket.holepunch_attempts.get(),
                "preferred_relay": network.preferred_relay,
                "global_v4": network.global_v4,
                "captive_portal": network.captive_portal,
            },
            "allowlist": self.allow.len(),
            "open_invitations": self.pairing.open_invitations(),
            "peers": peers,
        })
    }
}

#[cfg(unix)]
pub(crate) mod control {
    //! `cranibox-net.sock`: HTTP/1.1 + JSON, owner-only (0600), for the CLI.
    use super::*;
    use axum::{
        Json, Router,
        extract::{Path as UrlPath, State},
        http::StatusCode,
        routing::{get, post},
    };

    fn fail(error: anyhow::Error) -> (StatusCode, Json<Value>) {
        (
            StatusCode::BAD_REQUEST,
            Json(json!({"error": cranibox_net::diag::describe(&error)})),
        )
    }

    pub(crate) fn serve(
        socket: PathBuf,
        handle: Handle,
        stop: CancellationToken,
    ) -> Result<tokio::task::JoinHandle<()>> {
        let _ = std::fs::remove_file(&socket);
        let listener = tokio::net::UnixListener::bind(&socket)?;
        use std::os::unix::fs::PermissionsExt;
        std::fs::set_permissions(&socket, std::fs::Permissions::from_mode(0o600))?;
        let router = Router::new()
            .route(
                "/status",
                get(|State(h): State<Handle>| async move { Json(h.status().await) }),
            )
            .route(
                "/pair/invite",
                post(
                    |State(h): State<Handle>, Json(req): Json<PairInviteReq>| async move {
                        h.pair_invite(req).map(Json).map_err(fail)
                    },
                ),
            )
            .route(
                "/pair/accept",
                post(
                    |State(h): State<Handle>, Json(req): Json<PairAcceptReq>| async move {
                        h.pair_accept(req).await.map(Json).map_err(fail)
                    },
                ),
            )
            .route(
                "/pair/doctor",
                post(
                    |State(h): State<Handle>, Json(req): Json<Value>| async move {
                        Json(h.pair_doctor(req["link"].as_str()).await)
                    },
                ),
            )
            .route(
                "/pair/flows",
                get(|State(h): State<Handle>| async move { Json(h.pair_flows()) }),
            )
            .route(
                "/pair/{flow}/confirm",
                post(
                    |State(h): State<Handle>,
                     UrlPath(flow): UrlPath<String>,
                     Json(req): Json<PairConfirmReq>| async move {
                        h.pair_confirm(&flow, req)
                            .await
                            .map(|state| Json(json!({"state": state})))
                            .map_err(fail)
                    },
                ),
            )
            .with_state(handle);
        Ok(tokio::spawn(async move {
            let _ = axum::serve(listener, router)
                .with_graceful_shutdown(stop.cancelled_owned())
                .await;
            let _ = std::fs::remove_file(&socket);
        }))
    }

    /// Whether the node service answers on its control socket.
    pub async fn running(peers: &Path) -> bool {
        tokio::net::UnixStream::connect(peers.with_file_name(CONTROL_SOCKET))
            .await
            .is_ok()
    }

    /// Minimal client used by `cranibox peer pair …`.
    pub async fn call(
        peers: &Path,
        method: &str,
        path: &str,
        body: Option<Value>,
    ) -> Result<Value> {
        use tokio::io::{AsyncReadExt, AsyncWriteExt};
        let socket = peers.with_file_name(CONTROL_SOCKET);
        let mut stream = tokio::net::UnixStream::connect(&socket).await.context(
            "the Cranibox node service is not running (start it with `cranibox peer serve`)",
        )?;
        let body = body.map(|b| b.to_string()).unwrap_or_default();
        let request = format!(
            "{method} {path} HTTP/1.1\r\nhost: localhost\r\ncontent-type: application/json\r\ncontent-length: {}\r\nconnection: close\r\n\r\n{body}",
            body.len()
        );
        stream.write_all(request.as_bytes()).await?;
        let mut response = Vec::new();
        tokio::time::timeout(Duration::from_secs(120), stream.read_to_end(&mut response))
            .await
            .context("the node service did not answer")??;
        let text = String::from_utf8_lossy(&response);
        let (head, payload) = text
            .split_once("\r\n\r\n")
            .context("invalid control response")?;
        let ok = head.starts_with("HTTP/1.1 2");
        let payload = if head
            .to_ascii_lowercase()
            .contains("transfer-encoding: chunked")
        {
            dechunk(payload)
        } else {
            payload.to_owned()
        };
        let value: Value = serde_json::from_str(&payload).unwrap_or(Value::String(payload));
        ensure!(
            ok,
            "{}",
            value["error"].as_str().unwrap_or("request failed")
        );
        Ok(value)
    }
    fn dechunk(body: &str) -> String {
        let mut out = String::new();
        let mut rest = body;
        while let Some((size, tail)) = rest.split_once("\r\n") {
            let Ok(n) = usize::from_str_radix(size.trim(), 16) else {
                break;
            };
            if n == 0 || tail.len() < n {
                break;
            }
            out.push_str(&tail[..n]);
            rest = tail[n..].trim_start_matches("\r\n");
        }
        out
    }
}

/// `cranibox peer pair …`
#[derive(Debug, clap::Subcommand)]
pub enum PairCommand {
    /// Create a one-time pairing link and QR code (15 minutes).
    /// Without a flag: another device of yours (peers; shares devices and models).
    Invite {
        /// A guest: the new device may use this one (messages only until you allow
        /// more); this device gets nothing on it.
        #[arg(long, conflicts_with = "worker")]
        guest: bool,
        /// A controlled worker: this device may run tasks, commands, terminals and
        /// projects on the new device; the new device gets nothing on any of yours.
        #[arg(long)]
        worker: bool,
        /// Write the QR code SVG to this file.
        #[arg(long)]
        qr: Option<PathBuf>,
    },
    /// Open a pairing link from another device and show the pairing code.
    Accept { link: String },
    /// Confirm that the pairing code is the same on both devices (or --reject).
    Confirm {
        flow: String,
        #[arg(long)]
        reject: bool,
    },
    /// Pairings waiting for a decision on this device.
    Flows,
    /// Check this device's relay, UDP and DNS, and a pairing link (its expiry and the
    /// other device's relay), to see why pairing does not connect.
    Doctor {
        /// A pairing link to check (optional).
        link: Option<String>,
        /// Print the report as JSON.
        #[arg(long)]
        json: bool,
    },
    /// iroh endpoint, relays and paths.
    Status,
}

#[cfg(unix)]
pub async fn run(peers: PathBuf, command: PairCommand) -> Result<()> {
    let value = match command {
        PairCommand::Invite { guest, worker, qr } => {
            let purpose = if guest {
                PairPurpose::Guest
            } else if worker {
                PairPurpose::Worker
            } else {
                PairPurpose::OwnerDevice
            };
            let mut value = control::call(
                &peers,
                "POST",
                "/pair/invite",
                Some(json!({"purpose": purpose})),
            )
            .await?;
            if let Some(file) = qr {
                std::fs::write(&file, value["qr_svg"].as_str().unwrap_or_default())?;
            }
            value["qr_svg"] = json!("(omitted; use --qr FILE)");
            value
        }
        PairCommand::Accept { link } => {
            let mut value =
                control::call(&peers, "POST", "/pair/accept", Some(json!({"link": link}))).await?;
            // Say what confirming agrees to, from this (the joining) device's side.
            let means = match value["purpose"].as_str() {
                Some("owner_device") => {
                    "Peers: this device joins the inviter's devices and shares devices and models."
                }
                Some("guest") => {
                    "Guest: this device may use what the inviter allows; the inviter gets nothing here."
                }
                Some("worker") => {
                    "Worker: the inviter may run tasks, commands, terminals and projects on this device; this device gets nothing on the inviter."
                }
                _ => "",
            };
            if !means.is_empty() {
                value["means"] = json!(means);
            }
            value
        }
        PairCommand::Confirm { flow, reject } => {
            control::call(
                &peers,
                "POST",
                &format!("/pair/{flow}/confirm"),
                Some(json!({"match": !reject})),
            )
            .await?
        }
        PairCommand::Flows => control::call(&peers, "GET", "/pair/flows", None).await?,
        PairCommand::Doctor { link, json } => {
            let report = match control::running(&peers).await {
                true => serde_json::from_value::<Value>(
                    control::call(&peers, "POST", "/pair/doctor", Some(json!({"link": link})))
                        .await?,
                )?,
                // Without the node service: still check the link and the relays.
                false => serde_json::to_value(doctor_offline(&peers, link.as_deref()).await)?,
            };
            if json {
                report
            } else {
                print!("{}", render_doctor(&report));
                let failed = report["checks"]
                    .as_array()
                    .is_some_and(|c| c.iter().any(|c| c["status"] == "fail"));
                if failed {
                    std::process::exit(1);
                }
                return Ok(());
            }
        }
        PairCommand::Status => control::call(&peers, "GET", "/status", None).await?,
    };
    println!("{}", serde_json::to_string_pretty(&value)?);
    Ok(())
}
/// Doctor without a running node service: the link, configured relays and DNS.
#[cfg(unix)]
async fn doctor_offline(peers: &Path, link: Option<&str>) -> cranibox_net::diag::Report {
    let mut configured = iroh_config(peers).map(|c| c.relays).unwrap_or_default();
    configured.extend(Learned::read(peers).relays);
    let node_id = Config::read(peers).ok().map(|c| c.node_id);
    cranibox_net::diag::doctor(cranibox_net::diag::DoctorInput {
        network: None,
        configured_relays: configured,
        node_id: node_id.as_deref(),
        link,
        extra_roots: &[],
    })
    .await
}

/// Text form of a doctor report (also when it came from the node service as JSON).
#[cfg(unix)]
fn render_doctor(report: &Value) -> String {
    let mut out = String::new();
    for c in report["checks"].as_array().into_iter().flatten() {
        let mark = match c["status"].as_str() {
            Some("ok") => "ok  ",
            Some("warn") => "warn",
            Some("fail") => "FAIL",
            _ => " ?  ",
        };
        out.push_str(&format!(
            "[{mark}] {}: {}\n",
            c["name"].as_str().unwrap_or_default(),
            c["detail"].as_str().unwrap_or_default()
        ));
    }
    let hints: Vec<_> = report["hints"].as_array().into_iter().flatten().collect();
    if !hints.is_empty() {
        out.push_str("\nNext steps:\n");
        for hint in hints {
            out.push_str(&format!("  - {}\n", hint.as_str().unwrap_or_default()));
        }
    }
    out
}

#[cfg(not(unix))]
pub async fn run(_peers: PathBuf, _command: PairCommand) -> Result<()> {
    anyhow::bail!(
        "pairing from the command line is not available on this platform yet; use the app"
    )
}
