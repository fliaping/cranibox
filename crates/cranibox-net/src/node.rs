//! The node's iroh endpoint: identity reuse, relay order and connection pool.
use crate::{
    ALPN_PAIR, ALPN_PEER_FWD, ALPN_PEER_HOP, ALPN_PEER_HTTP, Lane, PathInfo, PathKind, addr,
};
use anyhow::{Context, Result, anyhow, ensure};
use cranibox_contracts::{
    config::IrohConfig,
    net::{IrohAddr, PathScope},
};
use futures_util::StreamExt;
use iroh::{
    Endpoint, EndpointAddr, EndpointId, RelayConfig, RelayMap, RelayMode, RelayUrl, SecretKey,
    Watcher,
    address_lookup::MemoryLookup,
    endpoint::{Connection, presets},
};
use std::{
    collections::HashMap,
    net::{Ipv4Addr, SocketAddr, SocketAddrV4},
    sync::Arc,
    time::{Duration, Instant},
};
use tokio::sync::Mutex;
use tokio_util::sync::CancellationToken;

/// How long the own relays may stay unreachable before the n0 relays are added.
const FALLBACK_AFTER: Duration = Duration::from_secs(10);
/// How long the own relays must stay healthy before the n0 relays are dropped again.
const RECOVER_AFTER: Duration = Duration::from_secs(60);
/// Pooled connections idle longer than this are closed.
pub const IDLE_CLOSE: Duration = Duration::from_secs(120);

/// Endpoint options. Built from the C5 [`IrohConfig`] plus test / advanced knobs.
#[derive(Clone, Debug, Default)]
pub struct Options {
    /// Own relays (normally the Hub's `--public-url`), tried first.
    pub relays: Vec<String>,
    /// Add the public n0 relays when the own relays are missing or unreachable.
    pub n0_fallback: bool,
    /// UDP port; 0 = ephemeral.
    pub bind_port: u16,
    /// Disable UDP/IP paths (relay only). Tests and locked-down networks.
    pub relay_only: bool,
    /// Extra trusted TLS roots (DER) for a relay behind a private CA.
    pub extra_roots: Vec<Vec<u8>>,
    /// Bearer presented to relays (one-time pairing access to a Hub relay).
    pub relay_auth: Option<String>,
    /// Disable n0 DNS/pkarr address lookup (tests; addresses come from tickets).
    pub no_address_lookup: bool,
    /// Find trusted devices on the local network (see [`crate::lan`]).
    pub lan: bool,
}
impl Options {
    pub fn from_config(config: &IrohConfig) -> Self {
        Self {
            relays: config.relays.clone(),
            n0_fallback: config.n0_fallback,
            bind_port: config.bind_port,
            lan: config.lan,
            ..Self::default()
        }
    }
}

fn own_relay_map(relays: &[String]) -> Result<RelayMap> {
    // QUIC address discovery is off for own relays: behind a TLS-terminating proxy or
    // Cloudflare Tunnel only HTTPS/WebSocket reaches the relay.
    let configs = relays
        .iter()
        .map(|r| Ok(RelayConfig::new(addr::normalize_relay(r)?, None)))
        .collect::<Result<Vec<_>>>()?;
    Ok(RelayMap::from_iter(configs))
}

/// Some gateways translate the UDP port towards every QAD server, but preserve
/// it towards nearby peers. QAD then sees a consistent mapping and iroh omits
/// the local port, especially when the socket was bound to port zero.
fn port_preserving_candidate(mapped: SocketAddrV4, bound: &[SocketAddr]) -> Option<SocketAddr> {
    let ip = *mapped.ip();
    if PathScope::for_ip(ip.into()) != PathScope::Internet
        || !matches!(ip.octets()[0], 1..=223)
        || ip.is_documentation()
        || crate::diag::is_fake_ip(&ip.into())
    {
        return None;
    }
    let port = bound.iter().find(|addr| addr.is_ipv4())?.port();
    (port != 0 && port != mapped.port()).then(|| SocketAddr::from((ip, port)))
}

pub(crate) struct Pooled {
    pub conn: Connection,
    pub used: Instant,
}

type DialGates = HashMap<(EndpointId, Lane), Arc<Mutex<()>>>;

#[derive(Clone, Copy)]
struct FailedDial {
    attempts: u8,
    next: Instant,
}
const DIAL_RETRY_INITIAL: Duration = Duration::from_secs(1);
const DIAL_RETRY_MAX: Duration = Duration::from_secs(60);

#[derive(Clone)]
pub struct IrohNode {
    endpoint: Endpoint,
    pub(crate) pool: Arc<Mutex<HashMap<(EndpointId, Lane), Pooled>>>,
    failed: Arc<Mutex<HashMap<(EndpointId, Lane), FailedDial>>>,
    /// One dial per peer and lane at a time; concurrent callers wait for it.
    dialing: Arc<std::sync::Mutex<DialGates>>,
    stop: CancellationToken,
    own_relays: Arc<std::sync::RwLock<Vec<RelayUrl>>>,
    n0_fallback: bool,
    extra_roots: Arc<Vec<Vec<u8>>>,
    /// Local-network lookup, started once the trusted peers are known.
    lan: Option<(MemoryLookup, SecretKey)>,
}

/// DNS resolver that never calls `ndk_context::android_context()`.
///
/// Prefer `getprop net.dns*`, then well-known public resolvers. The endpoint
/// still works when system DNS is a fake-IP or unreachable: pairing can use a
/// direct/LAN path, and the public nameservers are only a fallback.
#[cfg(target_os = "android")]
fn android_dns_resolver() -> iroh::dns::DnsResolver {
    use iroh::dns::{DnsResolver, NameserverConfig};
    use std::net::IpAddr;
    use std::process::Command;

    let mut ips = Vec::new();
    for key in ["net.dns1", "net.dns2", "net.dns3"] {
        let Ok(output) = Command::new("getprop").arg(key).output() else {
            continue;
        };
        if let Ok(ip) = String::from_utf8_lossy(&output.stdout)
            .trim()
            .parse::<IpAddr>()
        {
            if !ips.contains(&ip) {
                ips.push(ip);
            }
        }
    }
    if ips.is_empty() {
        ips.extend([
            "8.8.8.8".parse::<IpAddr>().unwrap(),
            "1.1.1.1".parse::<IpAddr>().unwrap(),
        ]);
    }
    let mut builder = DnsResolver::builder();
    for ip in ips {
        builder = builder.add_nameserver_config(NameserverConfig::udp(ip));
    }
    builder.build()
}

impl IrohNode {
    /// Bind the endpoint with the node's ed25519 signing seed as the iroh SecretKey.
    pub async fn bind(seed: &[u8; 32], options: Options) -> Result<Self> {
        let secret = SecretKey::from_bytes(seed);
        let lan = (options.lan && !options.relay_only).then(|| {
            (
                MemoryLookup::with_provenance("cranibox_lan"),
                secret.clone(),
            )
        });
        let own = own_relay_map(&options.relays)?;
        let own_relays: Vec<RelayUrl> = own.urls();
        let mode = if own.is_empty() {
            ensure!(
                options.n0_fallback,
                "iroh needs a relay: configure an own relay or enable the n0 fallback"
            );
            RelayMode::Default
        } else {
            RelayMode::Custom(own)
        };
        let mut builder = Endpoint::builder(presets::N0)
            .secret_key(secret)
            .relay_mode(mode)
            .alpns(vec![
                ALPN_PEER_HTTP.to_vec(),
                ALPN_PEER_FWD.to_vec(),
                ALPN_PEER_HOP.to_vec(),
                ALPN_PAIR.to_vec(),
            ]);
        // libcranibox.so is a standalone executable, not a JNI-loaded library, so
        // ndk_context is never initialized. iroh's default DnsResolver::new() reads
        // system DNS through JNI and panics (caught, but still printed) on Android.
        #[cfg(target_os = "android")]
        {
            builder = builder.dns_resolver(android_dns_resolver());
        }
        if options.no_address_lookup {
            builder = builder.clear_address_lookup();
        }
        if let Some((memory, _)) = &lan {
            builder = builder.address_lookup(memory.clone());
        }
        if options.relay_only {
            builder = builder.clear_ip_transports();
        } else if options.bind_port != 0 {
            builder = builder
                .bind_addr(SocketAddrV4::new(Ipv4Addr::UNSPECIFIED, options.bind_port))
                .context("invalid iroh bind port")?;
        }
        if !options.extra_roots.is_empty() {
            builder = builder.ca_tls_config(
                iroh::tls::CaTlsConfig::embedded().with_extra_roots(
                    options
                        .extra_roots
                        .iter()
                        .map(|der| rustls::pki_types::CertificateDer::from(der.clone())),
                ),
            );
        }
        let endpoint = builder.bind().await.context("bind iroh endpoint")?;
        if let Some(token) = &options.relay_auth {
            for url in &own_relays {
                endpoint
                    .insert_relay(
                        url.clone(),
                        Arc::new(RelayConfig::new(url.clone(), None).with_auth_token(token)),
                    )
                    .await;
            }
        }
        let node = Self {
            endpoint,
            pool: Arc::default(),
            failed: Arc::default(),
            dialing: Arc::default(),
            stop: CancellationToken::new(),
            own_relays: Arc::new(std::sync::RwLock::new(own_relays)),
            n0_fallback: options.n0_fallback,
            extra_roots: Arc::new(options.extra_roots.clone()),
            lan,
        };
        if !node.own_relays().is_empty() && options.n0_fallback {
            tokio::spawn(node.clone().relay_fallback());
        }
        if !options.relay_only {
            tokio::spawn(node.clone().watch_ipv4_mapping());
        }
        tokio::spawn(node.clone().sweep());
        Ok(node)
    }

    /// Register one extra candidate with QUIC itself so already relayed connections
    /// can also attempt it. Withdraw the old address on network changes.
    async fn watch_ipv4_mapping(self) {
        let mut reports = self.endpoint.net_report().stream();
        let mut current = None;
        loop {
            let report = tokio::select! {
                _ = self.stop.cancelled() => break,
                Some(report) = reports.next() => report,
            };
            let candidate = report
                .and_then(|r| r.global_v4)
                .and_then(|addr| port_preserving_candidate(addr, &self.endpoint.bound_sockets()));
            if candidate == current {
                continue;
            }
            if let Some(old) = current {
                self.endpoint.remove_external_addr(&old).await;
            }
            if let Some(new) = candidate {
                self.endpoint.add_external_addr(new).await;
            }
            current = candidate;
        }
    }

    /// Start announcing on the local network and learning addresses of `trusted` peers.
    pub fn start_lan(&self, trusted: crate::allow::Allowlist) {
        if let Some((memory, secret)) = self.lan.clone() {
            tokio::spawn(crate::lan::run(
                self.endpoint.clone(),
                secret,
                memory,
                trusted,
                self.stop.clone(),
            ));
        }
    }

    /// Own relays in preference order (configured, hub, learned from pairing).
    pub fn own_relays(&self) -> Vec<RelayUrl> {
        self.own_relays.read().unwrap().clone()
    }

    /// Start using a relay learned at runtime (the hub's relay from a pairing
    /// ticket) as an own relay, QAD off. A node that ran on the n0 relays only
    /// switches to it and keeps n0 as the fallback. Returns whether it was new.
    pub async fn adopt_relay(&self, relay: &str) -> Result<bool> {
        let url = addr::normalize_relay(relay)?;
        let was_empty = {
            let mut own = self.own_relays.write().unwrap();
            if own.contains(&url) {
                return Ok(false);
            }
            own.push(url.clone());
            own.len() == 1
        };
        self.endpoint
            .insert_relay(url.clone(), Arc::new(RelayConfig::new(url.clone(), None)))
            .await;
        if was_empty {
            // We were on the n0 default map: the own relay goes first now.
            for n0 in iroh::defaults::prod::default_relay_map().urls::<Vec<_>>() {
                self.endpoint.remove_relay(&n0).await;
            }
            if self.n0_fallback {
                tokio::spawn(self.clone().relay_fallback());
            }
        }
        tracing::info!("using relay {url}");
        Ok(true)
    }

    /// Extra trusted TLS roots for relays behind a private CA.
    pub fn extra_roots(&self) -> &[Vec<u8>] {
        &self.extra_roots
    }
    pub fn endpoint(&self) -> &Endpoint {
        &self.endpoint
    }
    pub fn id(&self) -> EndpointId {
        self.endpoint.id()
    }
    /// Our current address (EndpointId, home relay, direct addresses).
    pub fn addr(&self) -> IrohAddr {
        let mut out = addr::iroh_addr(&self.endpoint.addr());
        if out.relay_url.is_none() {
            out.relay_url = self.own_relays().first().map(|u| u.to_string());
        }
        out
    }
    /// Wait until a home relay is connected (or time out).
    pub async fn online(&self, timeout: Duration) -> Result<()> {
        tokio::time::timeout(timeout, self.endpoint.online())
            .await
            .context("iroh endpoint did not come online")
    }
    pub fn relays_connected(&self) -> Vec<(String, bool)> {
        self.endpoint
            .home_relay_status()
            .get()
            .iter()
            .map(|s| (s.url().to_string(), s.is_connected()))
            .collect()
    }

    /// Own relays first; the n0 relays join only while all own relays are unreachable.
    async fn relay_fallback(self) {
        let n0 = iroh::defaults::prod::default_relay_map();
        let mut fallback = false;
        let mut since = Instant::now();
        let mut interval = tokio::time::interval(Duration::from_secs(1));
        loop {
            tokio::select! { _ = self.stop.cancelled() => break, _ = interval.tick() => {} }
            if !fallback {
                let connected = self
                    .endpoint
                    .home_relay_status()
                    .get()
                    .iter()
                    .any(|s| s.is_connected() && self.own_relays().contains(s.url()));
                if connected {
                    since = Instant::now();
                } else if since.elapsed() >= FALLBACK_AFTER {
                    for relay in n0.relays::<Vec<_>>() {
                        self.endpoint
                            .insert_relay(relay.url.clone(), relay.clone())
                            .await;
                    }
                    tracing::warn!("own relay unreachable; using n0 public relays as fallback");
                    fallback = true;
                    since = Instant::now();
                }
                continue;
            }
            // In fallback the own relay may not be a home relay: probe it over HTTPS
            // every 15 s and return once it stayed reachable for RECOVER_AFTER.
            if !since.elapsed().as_secs().is_multiple_of(15) {
                continue;
            }
            let mut reachable = false;
            for url in &self.own_relays() {
                reachable |= crate::relay::ping(url.as_str(), &self.extra_roots).await;
            }
            if !reachable {
                since = Instant::now();
            } else if since.elapsed() >= RECOVER_AFTER {
                for url in n0.urls::<Vec<_>>() {
                    self.endpoint.remove_relay(&url).await;
                }
                tracing::info!("own relay reachable again; n0 relays removed");
                fallback = false;
                since = Instant::now();
            }
        }
    }

    async fn sweep(self) {
        let mut interval = tokio::time::interval(Duration::from_secs(15));
        loop {
            tokio::select! { _ = self.stop.cancelled() => break, _ = interval.tick() => {} }
            self.pool.lock().await.retain(|_, pooled| {
                let keep =
                    pooled.conn.close_reason().is_none() && pooled.used.elapsed() < IDLE_CLOSE;
                if !keep {
                    pooled.conn.close(crate::close::DONE.into(), b"idle");
                }
                keep
            });
        }
    }

    /// Dial `addr` and check that the TLS-authenticated id is the expected one.
    pub async fn connect(&self, addr: &EndpointAddr, alpn: &[u8]) -> Result<Connection> {
        let conn = self
            .endpoint
            .connect(addr.clone(), alpn)
            .await
            .context("iroh connect")?;
        ensure!(
            conn.remote_id() == addr.id,
            "remote EndpointId does not match the paired key"
        );
        Ok(conn)
    }

    /// A pooled peer-http connection to `addr` (reused across requests and streams).
    pub async fn peer_connection(&self, addr: &EndpointAddr) -> Result<Connection> {
        self.lane_connection(addr, Lane::Peer).await
    }

    /// A pooled connection to `addr` on `lane`.
    pub async fn lane_connection(&self, addr: &EndpointAddr, lane: Lane) -> Result<Connection> {
        let key = (addr.id, lane);
        // Requests that arrive while a dial is in flight wait for it and then reuse
        // its connection, instead of being refused by the backoff below.
        let gate = self
            .dialing
            .lock()
            .expect("dial gates")
            .entry(key)
            .or_default()
            .clone();
        let _dialing = gate.lock().await;
        let mut pool = self.pool.lock().await;
        if let Some(pooled) = pool.get_mut(&key)
            && pooled.conn.close_reason().is_none()
        {
            pooled.used = Instant::now();
            return Ok(pooled.conn.clone());
        }
        drop(pool);

        // Background synchronization can revisit an offline peer every second.
        // Suppress repeated dials with an exponential delay capped at one minute.
        let delay = {
            let mut failed = self.failed.lock().await;
            let now = Instant::now();
            if let Some(failure) = failed.get(&key)
                && failure.next > now
            {
                return Err(anyhow!(
                    "peer connection is in backoff; retry in {}s",
                    failure.next.duration_since(now).as_secs().saturating_add(1)
                ));
            }
            let attempts = failed
                .get(&key)
                .map_or(0, |entry| entry.attempts)
                .saturating_add(1);
            let delay = (DIAL_RETRY_INITIAL * (1u32 << attempts.saturating_sub(1).min(6)))
                .min(DIAL_RETRY_MAX);
            // Also bounds concurrent and cancelled dials. The reservation expires even
            // when an outer timeout drops this future before the connect returns.
            failed.insert(
                key,
                FailedDial {
                    attempts,
                    next: now + Duration::from_secs(15) + delay,
                },
            );
            delay
        };
        match tokio::time::timeout(Duration::from_secs(15), self.connect(addr, lane.alpn()))
            .await
            .context("peer dial timed out")
            .and_then(|result| result)
        {
            Ok(conn) => {
                self.failed.lock().await.remove(&key);
                self.pool.lock().await.insert(
                    key,
                    Pooled {
                        conn: conn.clone(),
                        used: Instant::now(),
                    },
                );
                Ok(conn)
            }
            Err(error) => {
                if let Some(failure) = self.failed.lock().await.get_mut(&key) {
                    failure.next = Instant::now() + delay;
                }
                Err(error)
            }
        }
    }

    /// Refresh a relayed forward without closing any streams. A new connection
    /// triggers iroh's NAT traversal for this peer. iroh opens a successful IP
    /// path on all connections to it, including the original forward.
    pub async fn probe_forward(&self, addr: &EndpointAddr) -> Result<()> {
        let current = self
            .pool
            .lock()
            .await
            .get(&(addr.id, Lane::Forward))
            .filter(|p| p.conn.close_reason().is_none())
            .map(|p| p.conn.clone());
        let Some(current) = current else {
            self.lane_connection(addr, Lane::Forward).await?;
            return Ok(());
        };
        if crate::path::info(&current).kind == PathKind::Direct {
            return Ok(());
        }
        let probe = self.connect(addr, ALPN_PEER_FWD).await?;
        // Path selection is per connection. A fresh dial can already be direct
        // while the old connection is still selecting the relay.
        let direct = |conn: &Connection| crate::path::info(conn).kind == PathKind::Direct;
        let _ = tokio::time::timeout(Duration::from_secs(8), async {
            let mut prior = current.paths_stream();
            let mut fresh = probe.paths_stream();
            while !direct(&current) && !direct(&probe) {
                tokio::select! {
                    path = prior.next() => if path.is_none() { break; },
                    path = fresh.next() => if path.is_none() { break; },
                }
            }
        })
        .await;
        if !direct(&current) && direct(&probe) && probe.close_reason().is_none() {
            let mut pool = self.pool.lock().await;
            if let Some(pooled) = pool.get_mut(&(addr.id, Lane::Forward))
                && pooled.conn.stable_id() == current.stable_id()
            {
                // Existing streams retain their connection. Never reinsert a removed peer.
                *pooled = Pooled {
                    conn: probe,
                    used: Instant::now(),
                };
                return Ok(());
            }
        }
        probe.close(crate::close::DONE.into(), b"path check complete");
        Ok(())
    }

    /// Prefer a live IP connection on either lane. For equal kinds report the
    /// forward, which carries the application and desktop traffic.
    pub async fn pool_path(&self, id: &EndpointId) -> Option<PathInfo> {
        let pool = self.pool.lock().await;
        [Lane::Forward, Lane::Peer]
            .iter()
            .filter_map(|lane| pool.get(&(*id, *lane)))
            .filter(|p| p.conn.close_reason().is_none())
            .map(|p| crate::path::info(&p.conn))
            .min_by_key(|path| match path.kind {
                PathKind::Direct => 0,
                PathKind::Relay => 1,
                PathKind::Unknown => 2,
            })
    }

    /// Close connections of peers that are no longer paired.
    pub async fn drop_peer(&self, id: &EndpointId) {
        let mut pool = self.pool.lock().await;
        let mut failed = self.failed.lock().await;
        for lane in [Lane::Peer, Lane::Forward, Lane::Hop] {
            if let Some(pooled) = pool.remove(&(*id, lane)) {
                pooled
                    .conn
                    .close(crate::close::NOT_ALLOWED.into(), b"unpaired");
            }
            failed.remove(&(*id, lane));
        }
    }

    pub async fn close(&self) {
        self.stop.cancel();
        for (_, pooled) in self.pool.lock().await.drain() {
            pooled.conn.close(crate::close::DONE.into(), b"shutdown");
        }
        self.endpoint.close().await;
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn translated_qad_port_also_tries_the_bound_ipv4_port() {
        let bound = [
            "[::]:41230".parse().unwrap(),
            "0.0.0.0:42001".parse().unwrap(),
        ];
        let mapped = "8.8.8.8:51002".parse().unwrap();
        assert_eq!(
            port_preserving_candidate(mapped, &bound),
            Some("8.8.8.8:42001".parse().unwrap())
        );
        assert_eq!(port_preserving_candidate(mapped, &bound[..1]), None);
        for addr in [
            "8.8.8.8:42001",
            "10.0.0.1:51002",
            "100.64.0.1:51002",
            "198.18.1.1:51002",
            "224.0.0.1:51002",
        ] {
            assert_eq!(
                port_preserving_candidate(addr.parse().unwrap(), &bound),
                None,
                "{addr}"
            );
        }
    }
}
