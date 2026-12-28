//! Access policy is target-owned and independent of transport grants.
use agent_workspace_runtime::{
    config,
    peers::config::{Config, Permissions},
};
use anyhow::{Context, Result, ensure};
pub use cranibox_contracts::access::*;
use cranibox_contracts::roster::RosterView;
use serde::{Deserialize, Serialize};
use std::{
    collections::BTreeMap,
    path::{Path, PathBuf},
};
pub(crate) mod api;
mod audit;
pub(crate) mod cli;
pub mod decision;
pub mod operations;
pub mod remote;
#[cfg(test)]
mod tests;

pub fn now() -> u64 {
    agent_workspace_runtime::peers::identity::now()
}
#[derive(Clone)]
pub struct Store {
    peers: PathBuf,
}
#[derive(Default, Serialize, Deserialize)]
struct State {
    #[serde(flatten)]
    policy: AccessPolicy,
    #[serde(default)]
    requests: BTreeMap<String, AccessRequest>,
    #[serde(default)]
    approvals: BTreeMap<String, Approval>,
    #[serde(default)]
    cooldown: BTreeMap<String, u64>,
    #[serde(default)]
    sessions: BTreeMap<String, ActiveSession>,
    #[serde(default)]
    refusals: BTreeMap<String, u64>,
    #[serde(default)]
    jobs: BTreeMap<String, JobAccess>,
    /// The grant credential each peer's modes were last derived from (see `reconcile`).
    #[serde(default)]
    derived: BTreeMap<String, String>,
    /// Explicitly delegated online updates, with the last job each manager may
    /// still inspect after restart. Old policies and desktop grants confer no delegation.
    #[serde(default, skip_serializing_if = "BTreeMap::is_empty")]
    shared_updates: BTreeMap<String, Option<String>>,
    /// Single-use challenges issued to the owner's other devices (see `remote`).
    #[serde(default, skip_serializing_if = "BTreeMap::is_empty")]
    challenges: BTreeMap<String, remote::Challenge>,
    /// Remote approval ids already used, kept until they could no longer be valid.
    #[serde(default, skip_serializing_if = "BTreeMap::is_empty")]
    assertions: BTreeMap<String, u64>,
    /// The owner's other devices may not decide requests waiting here.
    #[serde(default, skip_serializing_if = "std::ops::Not::not")]
    remote_off: bool,
    /// Wrong remote approval signatures per approving device (and `*` for all of them).
    #[serde(default, skip_serializing_if = "BTreeMap::is_empty")]
    lockouts: BTreeMap<String, remote::Lockout>,
    /// One-time migration flag: owner peers default to Allow for human interactive desktop & terminals.
    #[serde(default, skip_serializing_if = "std::ops::Not::not")]
    human_access_v2: bool,
}
// A job's approval also covers observing/cancelling that job, never starting another one.
#[derive(Serialize, Deserialize)]
struct JobAccess {
    session: ActiveSession,
    expires_at: Option<u64>,
}
#[derive(Clone, Debug)]
pub struct Decision {
    pub basis: String,
}
#[derive(Debug)]
pub enum Denied {
    Off {
        capability: Capability,
        target_name: String,
        hint: String,
    },
    ApprovalRequired {
        request_id: String,
        capability: Capability,
        expires_at: u64,
    },
    Cooldown {
        capability: Capability,
        expires_at: u64,
    },
    Unavailable(anyhow::Error),
}
impl Denied {
    pub fn response(self) -> (axum::http::StatusCode, axum::Json<serde_json::Value>) {
        use axum::{Json, http::StatusCode};
        use serde_json::json;
        let body = match self {
            Self::Off {
                capability,
                target_name,
                hint,
            } => {
                json!({"error":"capability_off","capability":capability,"target_name":target_name,"hint":hint})
            }
            Self::ApprovalRequired {
                request_id,
                capability,
                expires_at,
            } => {
                json!({"error":"approval_required","request_id":request_id,"capability":capability,"expires_at":expires_at})
            }
            Self::Cooldown {
                capability,
                expires_at,
            } => {
                json!({"error":"approval_cooldown","capability":capability,"expires_at":expires_at})
            }
            Self::Unavailable(_) => {
                return (
                    StatusCode::SERVICE_UNAVAILABLE,
                    Json(json!({"error":"access_store_unavailable"})),
                );
            }
        };
        (StatusCode::FORBIDDEN, Json(body))
    }
}

/// What the owner's own devices start with: automatic review. Where a reviewer can see
/// the operation (commands, files, projects, browser, spaces) it is allowed, so routine
/// ones run and the built-in rules and the configured reviewer send risky ones to a
/// person. An interactive terminal or the screen is a stream no reviewer can judge, so
/// opening one asks; remote updates, models and accounts ask every time whatever the mode.
/// The operation that only asks whether the model service answers.
pub const HEALTH: &str = "llm.health";
/// What a device does on its own, with nobody waiting for the answer: the liveness
/// probe of the model service, the installed and available version shown on a device
/// page, and the account sync between the owner's devices. They follow the capability
/// being on, never a person's approval, even where every other use of it asks.
///
/// Account sync reaches this point only from a device of the owner's identity over the
/// verified end-to-end channel: the owner compared codes on both devices to let it in,
/// and that confirmation is the approval. Its records stay signed and encrypted.
pub fn unattended(operation: Option<&Operation>) -> bool {
    operation.is_some_and(|o| {
        o.kind == HEALTH || o.kind == "update.check" || o.kind.starts_with("vault.")
    })
}
fn owner_mode(capability: Capability) -> Mode {
    use Capability::*;
    match capability {
        // One-time pairing grants direct human access (desktop, terminals, browser, routine exec).
        // Dangerous operations (confirm=true) still always ask; autonomous GUI control (Computer) asks.
        Messages | Activity | Exec | Projects | Browser | Spaces | Terminals | Desktop => {
            Mode::Allow
        }
        Computer | Update | Llm | Vault => Mode::Ask,
        PortForward => Mode::Off,
    }
}
/// What an owner device that joins later starts with: the same, and its accounts sync
/// from the start, which is what joining the identity means. Calling models through
/// another device still asks when it happens.
fn joined_mode(capability: Capability) -> Mode {
    match capability {
        Capability::Vault => Mode::Allow,
        other => owner_mode(other),
    }
}
/// The mode a grant implies: its capabilities allowed (remote updates are never part of a
/// grant), everything else off.
fn grant_mode(p: &Permissions, capability: Capability) -> Mode {
    if !matches!(capability, Capability::Update | Capability::PortForward) && granted(p, capability)
    {
        Mode::Allow
    } else {
        Mode::Off
    }
}
pub fn granted(p: &Permissions, capability: Capability) -> bool {
    match capability {
        Capability::Messages => p.messages,
        Capability::Terminals => p.terminals,
        Capability::Exec => p.exec,
        Capability::Projects => p.projects,
        Capability::Desktop => p.desktop,
        Capability::Computer => p.computer,
        Capability::Browser => p.browser,
        Capability::Spaces => p.spaces,
        Capability::Activity => p.activity,
        Capability::Llm => p.llm,
        Capability::Vault => p.vault,
        // The target admits owners and explicitly delegated, verified managers separately.
        Capability::Update => true,
        // Forwarding is a separate target-side opt-in, never implied by an older grant.
        Capability::PortForward => true,
    }
}
impl Store {
    pub fn new(peers: &Path) -> Self {
        Self {
            peers: peers.to_owned(),
        }
    }
    fn path(&self) -> PathBuf {
        self.peers.with_file_name("access-policy.json")
    }
    pub(crate) fn name(&self, node: &str) -> String {
        crate::app::known::load(&self.peers)
            .get(node)
            .map(|k| k.display(node))
            .or_else(|| {
                agent_workspace_runtime::peers::roster::RosterStore::load(
                    self.peers.with_file_name("models").join("roster.json"),
                )
                .ok()?
                .current()?
                .members
                .iter()
                .find(|m| m.node_id == node)
                .map(|m| m.name.clone())
                .filter(|name| !name.is_empty())
            })
            .unwrap_or_else(|| node.to_owned())
    }
    fn migrate(&self) -> Result<State> {
        let config = Config::read(&self.peers)?;
        let roster_path = self.peers.with_file_name("models").join("roster.json");
        let roster = if roster_path.exists() {
            Some(agent_workspace_runtime::peers::roster::RosterStore::load(
                roster_path,
            )?)
        } else {
            None
        };
        let mut state = State {
            human_access_v2: true,
            ..State::default()
        };
        let mut nodes: std::collections::BTreeSet<_> = config.grants.keys().cloned().collect();
        if let Some(roster) = roster.as_ref().and_then(|r| r.current()) {
            nodes.extend(
                roster
                    .members
                    .iter()
                    .filter(|m| m.node_id != config.node_id)
                    .map(|m| m.node_id.clone()),
            );
        }
        for node in nodes {
            let owner = roster.as_ref().is_some_and(|r| r.is_owner_node(&node));
            let modes = Capability::ALL
                .into_iter()
                .map(|c| {
                    let mode = if owner {
                        owner_mode(c)
                    } else {
                        config
                            .grants
                            .get(&node)
                            .map_or(Mode::Off, |g| grant_mode(&g.permissions, c))
                    };
                    (c, mode)
                })
                .collect();
            if let Some(grant) = config.grants.get(&node) {
                state.derived.insert(node.clone(), grant.credential.clone());
            }
            state.policy.peers.insert(node, modes);
        }
        Ok(state)
    }
    /// A grant issued after the migration (by the CLI, the app or pairing) is the owner's
    /// explicit choice for a non-owner peer: its capabilities become allowed and the others
    /// off. Modes changed later stay until the peer's credential changes again. Owner
    /// devices keep their modes.
    fn reconcile(&self, state: &mut State, at: u64) -> Result<()> {
        let Ok(config) = Config::read(&self.peers) else {
            return Ok(());
        };
        state.shared_updates.retain(|node, _| {
            config.grants.get(node).is_some_and(|grant| {
                state.derived.get(node) == Some(&grant.credential)
                    && grant.peer.as_ref().is_some_and(|p| p.verified)
                    && !config.routes.contains_key(node)
                    && state.policy.mode(node, Capability::Update) != Mode::Off
            })
        });
        state
            .derived
            .retain(|node, _| config.grants.contains_key(node));
        let mut roster = None;
        for (node, grant) in &config.grants {
            if state.derived.get(node) == Some(&grant.credential) {
                continue;
            }
            let roster = match &roster {
                Some(roster) => roster,
                None => roster.insert({
                    let path = self.peers.with_file_name("models").join("roster.json");
                    path.exists()
                        .then(|| agent_workspace_runtime::peers::roster::RosterStore::load(path))
                        .transpose()?
                }),
            };
            if !roster.as_ref().is_some_and(|r| r.is_owner_node(node)) {
                for capability in Capability::ALL {
                    let mode = grant_mode(&grant.permissions, capability);
                    if state.policy.mode(node, capability) == mode {
                        continue;
                    }
                    self.event(
                        EventKind::PolicyChanged,
                        Some(node),
                        Some(capability),
                        None,
                        None,
                        &serde_json::to_string(&mode)?,
                        at,
                    )?;
                    state
                        .policy
                        .peers
                        .entry(node.clone())
                        .or_insert_with(defaults)
                        .insert(capability, mode);
                }
            }
            state.derived.insert(node.clone(), grant.credential.clone());
        }
        // An owner device that joined after this store was created has no modes of its
        // own yet. It starts like the ones that were there from the beginning, instead
        // of falling back to messages only. Saved modes are never touched.
        let path = self.peers.with_file_name("models").join("roster.json");
        if path.exists()
            && let Ok(store) = agent_workspace_runtime::peers::roster::RosterStore::load(path)
            && let Some(current) = store.current()
        {
            for member in &current.members {
                let node = &member.node_id;
                if *node == config.node_id || state.policy.peers.contains_key(node) {
                    continue;
                }
                for capability in Capability::ALL {
                    let mode = joined_mode(capability);
                    if state.policy.mode(node, capability) != mode {
                        self.event(
                            EventKind::PolicyChanged,
                            Some(node),
                            Some(capability),
                            None,
                            None,
                            &serde_json::to_string(&mode)?,
                            at,
                        )?;
                    }
                }
                state.policy.peers.insert(
                    node.clone(),
                    Capability::ALL
                        .into_iter()
                        .map(|c| (c, joined_mode(c)))
                        .collect(),
                );
            }
            // One-time seamless upgrade for existing owner devices still on old defaults
            // where human interactive Desktop/Terminals were Ask: upgrade Ask -> Allow
            // while keeping explicit Off and Agent Computer Use (Ask) intact.
            if !state.human_access_v2 {
                for member in &current.members {
                    let node = &member.node_id;
                    if *node == config.node_id {
                        continue;
                    }
                    if let Some(modes) = state.policy.peers.get_mut(node) {
                        for cap in [Capability::Desktop, Capability::Terminals] {
                            if modes.get(&cap) == Some(&Mode::Ask) {
                                modes.insert(cap, Mode::Allow);
                                self.event(
                                    EventKind::PolicyChanged,
                                    Some(node),
                                    Some(cap),
                                    None,
                                    None,
                                    "\"allow\"",
                                    at,
                                )?;
                            }
                        }
                    }
                }
                state.human_access_v2 = true;
            }
        } else if !state.human_access_v2 {
            state.human_access_v2 = true;
        }
        Ok(())
    }
    fn transaction<T>(&self, at: u64, edit: impl FnOnce(&mut State) -> Result<T>) -> Result<T> {
        let path = self.path();
        let _lock = config::lock_credentials(&path).context("lock access policy")?;
        let mut state: State = if path.exists() {
            serde_json::from_slice(&std::fs::read(&path).context("read access policy")?)
                .context("decode access policy")?
        } else {
            self.migrate()?
        };
        let before = serde_json::to_vec(&state)?;
        self.reconcile(&mut state, at)?;
        self.expire(&mut state, at)?;
        let result = edit(&mut state);
        let after = serde_json::to_vec(&state)?;
        if before != after || !path.exists() {
            config::write_private(&path, &after, true).context("save access policy")?;
        }
        result
    }
    pub fn initialize(&self) -> Result<()> {
        self.transaction(now(), |state| {
            // A process restart ended transports; only terminals retain reconnect grace.
            let sessions = std::mem::take(&mut state.sessions);
            for session in sessions.into_values() {
                self.end(state, &session, now())?;
            }
            // Approvals live only as long as this process: after a restart every device
            // asks again. Allow modes are settings and stay.
            for approval in std::mem::take(&mut state.approvals).into_values() {
                self.event(
                    EventKind::Expired,
                    Some(&approval.from),
                    Some(approval.capability),
                    approval.session_key.as_deref(),
                    Some(&approval.id),
                    "restart",
                    now(),
                )?;
                if let Some(request) = state.requests.get_mut(&approval.id) {
                    request.state = RequestState::Expired;
                }
            }
            state.jobs.clear();
            Ok(())
        })
    }
    #[allow(clippy::too_many_arguments)]
    fn event(
        &self,
        kind: EventKind,
        node: Option<&str>,
        capability: Option<Capability>,
        key: Option<&str>,
        basis: Option<&str>,
        result: &str,
        at: u64,
    ) -> Result<()> {
        self.append(AuditEvent {
            index: 0,
            at,
            event: kind,
            from: node.map(str::to_owned),
            name: node.map(|n| self.name(n)),
            capability,
            session_key: key.map(str::to_owned),
            basis: basis.map(str::to_owned),
            result: result.into(),
            prev: String::new(),
            operation: None,
            status: None,
            transport: None,
            detail: None,
            review: None,
            remote: None,
        })
    }
    fn append(&self, event: AuditEvent) -> Result<()> {
        audit::append(&self.peers.with_file_name("access-audit.jsonl"), event)
    }
    /// Appends one remote operation and its outcome to this device's audit chain.
    pub fn record(&self, record: OperationRecord<'_>) -> Result<()> {
        let _lock = config::lock_credentials(&self.path()).context("lock access policy")?;
        self.append(AuditEvent {
            index: 0,
            at: now(),
            event: EventKind::Operation,
            from: Some(record.node.into()),
            name: Some(self.name(record.node)),
            capability: record.capability,
            session_key: None,
            basis: record.basis.map(str::to_owned),
            result: record.result.into(),
            prev: String::new(),
            operation: Some(record.operation.clone()),
            status: Some(record.status),
            transport: Some(record.transport.into()),
            detail: record.detail.filter(|d| !d.is_empty()),
            review: record.review,
            remote: None,
        })
    }
    fn expire(&self, state: &mut State, at: u64) -> Result<()> {
        for r in state
            .requests
            .values_mut()
            .filter(|r| r.state == RequestState::Pending && r.expires_at <= at)
        {
            self.event(
                EventKind::Expired,
                Some(&r.from),
                Some(r.capability),
                Some(&r.session_key),
                Some(&r.id),
                "request",
                at,
            )?;
            r.state = RequestState::Expired;
        }
        let expired: Vec<_> = state
            .approvals
            .values()
            .filter(|a| a.expires_at.is_some_and(|e| e <= at))
            .cloned()
            .collect();
        for a in expired {
            self.event(
                EventKind::Expired,
                Some(&a.from),
                Some(a.capability),
                a.session_key.as_deref(),
                Some(&a.id),
                "approval",
                at,
            )?;
            state.approvals.remove(&a.id);
            if let Some(request) = state.requests.get_mut(&a.id) {
                request.state = RequestState::Expired;
            }
        }
        state.cooldown.retain(|_, e| *e > at);
        state
            .jobs
            .retain(|_, job| job.expires_at.is_none_or(|e| e > at));
        state.refusals.retain(|_, minute| *minute >= at / 60);
        state.challenges.retain(|_, c| c.expires_at + 60 > at);
        state.assertions.retain(|_, until| *until > at);
        state.lockouts.retain(|_, l| !l.stale(at));
        state.requests.retain(|_, r| {
            r.state == RequestState::Pending || r.expires_at.saturating_add(86400) > at
        });
        Ok(())
    }
    /// `once`: the operation always needs an approval for exactly this call; neither Allow
    /// mode nor a timed approval covers it.
    fn decision(
        state: &State,
        node: &str,
        capability: Capability,
        key: &str,
        once: bool,
    ) -> Option<Decision> {
        let mode = state.policy.mode(node, capability);
        if mode == Mode::Off {
            return None;
        }
        let delegated = capability == Capability::Update && state.shared_updates.contains_key(node);
        let once = once || delegated;
        if state.policy.approvals_disabled && !delegated {
            return Some(Decision {
                basis: "approvals_disabled".into(),
            });
        }
        if mode == Mode::Allow && !capability.requires_approval() && !once {
            return Some(Decision {
                basis: "allow".into(),
            });
        }
        state
            .approvals
            .values()
            .find(|a| {
                a.from == node
                    && a.capability == capability
                    && ((a.scope == ApprovalScope::Until && !once)
                        || a.session_key.as_deref() == Some(key))
            })
            .map(|a| Decision {
                basis: a.id.clone(),
            })
    }
    /// Logs a refusal with the operation that was refused, so the person can see what
    /// the other device tried to do. The same refusal is logged once per minute.
    fn refused(
        &self,
        state: &mut State,
        node: &str,
        capability: Capability,
        reason: &str,
        refused: Refused<'_>,
        at: u64,
    ) -> Result<()> {
        let kind = refused.operation.map_or("", |o| o.kind.as_str());
        if state
            .refusals
            .insert(format!("{node}:{capability}:{kind}:{reason}"), at / 60)
            != Some(at / 60)
        {
            self.append(AuditEvent {
                index: 0,
                at,
                event: EventKind::Refused,
                from: Some(node.to_owned()),
                name: Some(self.name(node)),
                capability: Some(capability),
                session_key: None,
                basis: None,
                result: reason.into(),
                prev: String::new(),
                operation: refused.operation.cloned(),
                status: None,
                transport: None,
                detail: refused.detail.cloned(),
                review: None,
                remote: None,
            })?;
        }
        Ok(())
    }
    pub fn authorize(
        &self,
        node: &str,
        capability: Capability,
        key: &str,
    ) -> std::result::Result<Decision, Denied> {
        self.authorize_at(node, capability, key, now())
    }
    /// Like `authorize`, with the operation the call performs: a new approval request
    /// carries it so the prompt can say what will happen, and a `confirm` operation is
    /// never covered by Allow mode or a timed approval.
    pub fn authorize_for(
        &self,
        node: &str,
        capability: Capability,
        key: &str,
        operation: Option<&Operation>,
        context: Pending<'_>,
    ) -> std::result::Result<Decision, Denied> {
        self.authorize_op(node, capability, key, operation, context, now())
    }
    fn authorize_at(
        &self,
        node: &str,
        capability: Capability,
        key: &str,
        at: u64,
    ) -> std::result::Result<Decision, Denied> {
        self.authorize_op(node, capability, key, None, Pending::default(), at)
    }
    /// A review that does not answer `allow` turns the operation into a one-time
    /// approval, exactly like a rule finding: Allow mode and time grants no longer cover it.
    fn authorize_op(
        &self,
        node: &str,
        capability: Capability,
        key: &str,
        operation: Option<&Operation>,
        context: Pending<'_>,
        at: u64,
    ) -> std::result::Result<Decision, Denied> {
        let once = operation.is_some_and(|o| o.confirm) || decision::escalates(context.review);
        self.transaction(at, |state| {
            ensure!(
                !key.is_empty() && key.len() <= 512,
                "invalid access session key"
            );
            if let Some(decision) = Self::decision(state, node, capability, key, once) {
                return Ok(Ok(decision));
            }
            if state.policy.mode(node, capability) == Mode::Off {
                self.refused(
                    state,
                    node,
                    capability,
                    "off",
                    Refused {
                        operation,
                        detail: context.detail,
                    },
                    at,
                )?;
                let target_name = crate::device_info::local().name.clone();
                let hint = format!(
                    "On {target_name}, open Devices, select {}, and allow {capability} on its Access tab.",
                    self.name(node)
                );
                return Ok(Err(Denied::Off {
                    capability,
                    target_name,
                    hint,
                }));
            }
            // Never a person's decision. Using a model or installing an update still is.
            if unattended(operation) {
                return Ok(Ok(Decision {
                    basis: "unattended".into(),
                }));
            }
            if let Some(expires_at) = state.cooldown.get(node).copied() {
                self.refused(
                    state,
                    node,
                    capability,
                    "cooldown",
                    Refused {
                        operation,
                        detail: context.detail,
                    },
                    at,
                )?;
                return Ok(Err(Denied::Cooldown {
                    capability,
                    expires_at,
                }));
            }
            if let Some(r) = state
                .requests
                .values()
                .find(|r| r.from == node && r.state == RequestState::Pending)
                .cloned()
            {
                self.refused(
                    state,
                    node,
                    capability,
                    "approval_pending",
                    Refused {
                        operation,
                        detail: context.detail,
                    },
                    at,
                )?;
                return Ok(Err(Denied::ApprovalRequired {
                    request_id: r.id.clone(),
                    capability: r.capability,
                    expires_at: r.expires_at,
                }));
            }
            let request = AccessRequest {
                id: uuid::Uuid::new_v4().to_string(),
                from: node.into(),
                name: self.name(node),
                capability,
                session_key: key.into(),
                created_at: at,
                expires_at: at + 120,
                state: RequestState::Pending,
                path: Config::read(&self.peers).ok().and_then(|c| {
                    crate::app::paths::load(&self.peers)
                        .get(&c.node_id)
                        .and_then(|row| row.get(node))
                        .and_then(|p| serde_json::to_value(p).ok())
                }),
                operation: operation.cloned(),
                detail: context.detail.cloned().filter(|d| !d.is_empty()),
                review: context.review.cloned(),
            };
            self.append(AuditEvent {
                index: 0,
                at,
                event: EventKind::RequestCreated,
                from: Some(node.into()),
                name: Some(request.name.clone()),
                capability: Some(capability),
                session_key: Some(key.into()),
                basis: Some(request.id.clone()),
                result: "pending".into(),
                prev: String::new(),
                operation: operation.cloned(),
                status: None,
                transport: None,
                detail: request.detail.clone(),
                review: request.review.clone(),
                remote: None,
            })?;
            let denied = Denied::ApprovalRequired {
                request_id: request.id.clone(),
                capability,
                expires_at: request.expires_at,
            };
            state.requests.insert(request.id.clone(), request);
            Ok(Err(denied))
        })
        .map_err(Denied::Unavailable)?
    }
    pub fn permitted(&self, node: &str, capability: Capability, key: &str) -> bool {
        self.transaction(now(), |state| {
            Ok(Self::decision(state, node, capability, key, false).is_some())
        })
        .unwrap_or(false)
    }
    pub fn is_enabled(&self, node: &str, capability: Capability) -> bool {
        self.transaction(now(), |state| {
            Ok(state.policy.mode(node, capability) != Mode::Off)
        })
        .unwrap_or(false)
    }
    /// Only a one-way, verified pairing can receive a delegation. The local
    /// relationship is recorded at pairing, never taken from peer advertisements.
    fn shared_manager(&self, node: &str) -> bool {
        use cranibox_contracts::app::Relation;
        matches!(
            crate::app::known::load(&self.peers)
                .get(node)
                .and_then(|k| k.relation),
            Some(Relation::Guest | Relation::Controller)
        ) && Config::read(&self.peers).is_ok_and(|config| {
            !config.routes.contains_key(node)
                && config
                    .grants
                    .get(node)
                    .and_then(|g| g.peer.as_ref())
                    .is_some_and(|p| p.verified)
        })
    }
    pub(crate) fn shared_update(&self, node: &str, credential: &str, job: Option<&str>) -> bool {
        self.transaction(now(), |state| {
            Ok(state.shared_updates.get(node).is_some_and(|last| {
                job.is_none_or(|id| last.as_deref() == Some(id))
                    && state
                        .derived
                        .get(node)
                        .is_some_and(|current| current == credential)
                    && state.policy.mode(node, Capability::Update) != Mode::Off
                    && self.shared_manager(node)
            }))
        })
        .unwrap_or(false)
    }
    pub fn approvals_disabled(&self) -> Result<bool> {
        self.transaction(now(), |state| Ok(state.policy.approvals_disabled))
    }
    /// Local-owner setting. Transport authentication and disabled capabilities
    /// remain enforced by their existing checks.
    pub fn set_approvals_enabled(&self, enabled: bool) -> Result<()> {
        let at = now();
        self.transaction(at, |state| {
            if state.policy.approvals_disabled != enabled {
                return Ok(());
            }
            self.event(
                EventKind::PolicyChanged,
                None,
                None,
                None,
                Some("approvals"),
                if enabled { "enabled" } else { "disabled" },
                at,
            )?;
            state.policy.approvals_disabled = !enabled;
            if !enabled {
                for request in state
                    .requests
                    .values_mut()
                    .filter(|r| r.state == RequestState::Pending)
                {
                    self.event(
                        EventKind::Expired,
                        Some(&request.from),
                        Some(request.capability),
                        Some(&request.session_key),
                        Some(&request.id),
                        "approvals_disabled",
                        at,
                    )?;
                    request.state = RequestState::Expired;
                }
                state.challenges.clear();
                state.cooldown.clear();
            } else {
                // A bypass session must not become a persistent grant after the
                // owner restores approvals. Live guards observe these removals.
                let ended: Vec<_> = state
                    .sessions
                    .values()
                    .filter(|s| s.basis == "approvals_disabled")
                    .cloned()
                    .collect();
                for session in ended {
                    state.sessions.remove(&session.id);
                    self.end(state, &session, at)?;
                }
            }
            Ok(())
        })
    }
    pub fn change(&self, node: &str, changes: BTreeMap<Capability, Mode>) -> Result<()> {
        ensure!(
            agent_workspace_runtime::protocol::valid_node_id(node),
            "invalid node ID"
        );
        ensure!(!changes.is_empty(), "empty policy change");
        let explicit_update = changes.len() == 1 && changes.contains_key(&Capability::Update);
        self.transaction(now(), |state| {
            for (capability, mode) in changes {
                // Saving the whole form must not withdraw approvals for unchanged modes.
                if state.policy.peers.contains_key(node)
                    && state.policy.mode(node, capability) == mode
                    && !(explicit_update
                        && mode != Mode::Off
                        && !state.shared_updates.contains_key(node)
                        && self.shared_manager(node))
                {
                    continue;
                }
                self.event(
                    EventKind::PolicyChanged,
                    Some(node),
                    Some(capability),
                    None,
                    None,
                    &serde_json::to_string(&mode)?,
                    now(),
                )?;
                if capability == Capability::Update {
                    if mode != Mode::Off && self.shared_manager(node) && !self.owner_peer(node) {
                        state.shared_updates.insert(node.into(), None);
                    } else {
                        state.shared_updates.remove(node);
                    }
                }
                state
                    .policy
                    .peers
                    .entry(node.into())
                    .or_insert_with(defaults)
                    .insert(capability, mode);
                state
                    .approvals
                    .retain(|_, a| a.from != node || a.capability != capability);
                state
                    .jobs
                    .retain(|_, j| j.session.from != node || j.session.capability != capability);
                for request in state.requests.values_mut().filter(|r| {
                    r.from == node
                        && r.capability == capability
                        && matches!(r.state, RequestState::Pending | RequestState::Approved)
                }) {
                    request.state = RequestState::Denied;
                }
            }
            Ok(())
        })
    }
    pub fn decide(&self, id: &str, input: DecideRequest) -> Result<AccessRequest> {
        self.decide_at(id, input, now())
    }
    fn decide_at(&self, id: &str, input: DecideRequest, at: u64) -> Result<AccessRequest> {
        self.transaction(at, |state| self.decide_in(state, id, input, at, None))
    }
    /// Records the decision. `remote`: it was made on another of the owner's devices.
    fn decide_in(
        &self,
        state: &mut State,
        id: &str,
        input: DecideRequest,
        at: u64,
        remote: Option<&RemoteRecord>,
    ) -> Result<AccessRequest> {
        let by = remote.map_or_else(|| "local".to_owned(), |r| format!("remote:{}", r.device));
        let r = state
            .requests
            .get_mut(id)
            .context("unknown access request")?;
        ensure!(
            r.state == RequestState::Pending,
            "request already decided or expired"
        );
        let mut event = AuditEvent {
            index: 0,
            at,
            event: EventKind::Denied,
            from: Some(r.from.clone()),
            name: Some(self.name(&r.from)),
            capability: Some(r.capability),
            session_key: Some(r.session_key.clone()),
            basis: Some(id.into()),
            result: if remote.is_some() {
                "remote".into()
            } else {
                "local".into()
            },
            prev: String::new(),
            operation: r.operation.clone(),
            status: None,
            transport: None,
            detail: None,
            review: None,
            remote: remote.cloned(),
        };
        if input.decision == ApprovalDecision::Deny {
            self.append(event)?;
            r.state = RequestState::Denied;
            state.cooldown.insert(r.from.clone(), at + 60);
        } else {
            let mut scope = input.scope.context("approval scope required")?;
            // A confirm-every-time operation, or one the reviewer flagged, is approved
            // for this one call only.
            if r.operation.as_ref().is_some_and(|o| o.confirm)
                || (r.capability == Capability::Update
                    && state.shared_updates.contains_key(&r.from))
                || decision::escalates(r.review.as_ref())
            {
                scope = DurationScope::Session;
            }
            let (scope, expires_at) = scope_expiry(scope, at);
            event.event = EventKind::Approved;
            event.result = format!(
                "{}:{}",
                if remote.is_some() { "remote" } else { "local" },
                scope_name(input.scope)
            );
            self.append(event)?;
            r.state = RequestState::Approved;
            state.approvals.insert(
                id.into(),
                Approval {
                    id: id.into(),
                    from: r.from.clone(),
                    capability: r.capability,
                    scope,
                    session_key: (scope == ApprovalScope::Session).then(|| r.session_key.clone()),
                    expires_at,
                    approved_by: by,
                    approved_at: at,
                },
            );
        }
        Ok(r.clone())
    }
    pub fn request(&self, id: &str, requester: &str) -> Result<Option<AccessRequest>> {
        self.transaction(now(), |state| {
            Ok(state
                .requests
                .get(id)
                .filter(|r| r.from == requester)
                .cloned())
        })
    }
    pub fn revoke(&self, id: Option<&str>, emergency: bool) -> Result<()> {
        self.transaction(now(), |state| {
            self.event(
                if emergency {
                    EventKind::EmergencyDisconnect
                } else {
                    EventKind::Denied
                },
                None,
                None,
                None,
                id,
                "revoked",
                now(),
            )?;
            state
                .approvals
                .retain(|key, _| id.is_some_and(|id| id != key));
            state
                .jobs
                .retain(|_, j| !emergency && id.is_some_and(|id| id != j.session.basis));
            for r in state.requests.values_mut().filter(|r| {
                matches!(r.state, RequestState::Pending | RequestState::Approved)
                    && (emergency || id.is_none() || id == Some(r.id.as_str()))
            }) {
                r.state = RequestState::Denied;
            }
            // Clearing the session records makes their live guards fail even in allow mode.
            let ended: Vec<_> = state
                .sessions
                .values()
                .filter(|s| emergency || id.is_none() || id == Some(s.basis.as_str()))
                .cloned()
                .collect();
            for session in ended {
                state.sessions.remove(&session.id);
                self.end(state, &session, now())?;
            }
            Ok(())
        })
    }
    pub fn start(&self, node: &str, capability: Capability, key: &str) -> Result<Session> {
        self.start_for(node, capability, key, false)
    }
    pub fn start_for(
        &self,
        node: &str,
        capability: Capability,
        key: &str,
        once: bool,
    ) -> Result<Session> {
        let session = self.transaction(now(), |state| {
            let decision = Self::decision(state, node, capability, key, once)
                .context("access changed before session start")?;
            if !matches!(capability, Capability::Desktop | Capability::PortForward)
                && state
                    .approvals
                    .get(&decision.basis)
                    .is_some_and(|a| a.scope == ApprovalScope::Session)
            {
                ensure!(
                    !state.sessions.values().any(|s| s.basis == decision.basis),
                    "session already attached"
                );
            }
            let session = ActiveSession {
                id: uuid::Uuid::new_v4().to_string(),
                from: node.into(),
                name: self.name(node),
                capability,
                session_key: key.into(),
                started_at: now(),
                basis: decision.basis,
            };
            self.event(
                EventKind::SessionStarted,
                Some(node),
                Some(capability),
                Some(key),
                Some(&session.basis),
                "started",
                now(),
            )?;
            if let Some(a) = state
                .approvals
                .get_mut(&session.basis)
                .filter(|a| a.scope == ApprovalScope::Session)
            {
                a.expires_at = None;
            }
            state.sessions.insert(session.id.clone(), session.clone());
            Ok(session)
        })?;
        Ok(Session {
            store: self.clone(),
            session,
            once,
        })
    }
    fn end(&self, state: &mut State, session: &ActiveSession, at: u64) -> Result<()> {
        self.event(
            EventKind::SessionEnded,
            Some(&session.from),
            Some(session.capability),
            Some(&session.session_key),
            Some(&session.basis),
            "ended",
            at,
        )?;
        for job in state
            .jobs
            .values_mut()
            .filter(|j| j.session.id == session.id)
        {
            job.expires_at = Some(job.expires_at.map_or(at + 600, |e| e.min(at + 600)));
        }
        let still_active = state
            .sessions
            .values()
            .any(|s| s.id != session.id && s.basis == session.basis);
        if !still_active
            && let Some(a) = state
                .approvals
                .get_mut(&session.basis)
                .filter(|a| a.scope == ApprovalScope::Session)
        {
            if matches!(
                session.capability,
                Capability::Terminals | Capability::Desktop
            ) {
                a.expires_at = Some(at + 60);
            } else {
                state.approvals.remove(&session.basis);
                if let Some(r) = state.requests.get_mut(&session.basis) {
                    r.state = RequestState::Expired;
                }
            }
        }
        Ok(())
    }
    pub fn job_decision(
        &self,
        node: &str,
        capability: Capability,
        id: &str,
    ) -> Result<Option<Decision>> {
        self.transaction(now(), |state| {
            Ok(state
                .jobs
                .get(&format!("{node}:{capability}:{id}"))
                .filter(|_| state.policy.mode(node, capability) != Mode::Off)
                .map(|j| Decision {
                    basis: j.session.basis.clone(),
                }))
        })
    }
    /// A remote restart must not cut off interactive work or the operator's only console.
    pub(crate) async fn update_busy(&self) -> Result<bool> {
        self.update_busy_for_host(cranibox_desktop::windows_service_mode())
            .await
    }

    async fn update_busy_for_host(&self, console_service: bool) -> Result<bool> {
        use agent_workspace_runtime::peers::config::DesktopProtocol;
        let (work, desktop) = self.transaction(now(), |state| {
            let active = |cap| state.sessions.values().any(|s| s.capability == cap);
            Ok((
                active(Capability::Terminals)
                    || active(Capability::Exec)
                    || active(Capability::Computer),
                active(Capability::Desktop),
            ))
        })?;
        if work {
            return Ok(true);
        }
        // The signaling socket can outlive video by hours, or close while WebRTC
        // continues. Ask the configured loopback host, without holding the policy lock.
        let Some(host) = Config::read(&self.peers)?
            .desktop
            .filter(|d| d.protocol == DesktopProtocol::Tailremote)
        else {
            return Ok(desktop);
        };
        host.validate()?;
        // The console host gets a new port on session changes. Never query a stale
        // port that may now belong to an unrelated process. While the record is
        // being replaced, keep the existing signaling-session fallback.
        let address = if console_service {
            let state_dir = self.peers.parent().unwrap_or(Path::new("."));
            let Some(address) = cranibox_desktop::console_host_addr(state_dir) else {
                return Ok(desktop);
            };
            address
        } else {
            host.address
        };
        let status = async {
            let mut response = reqwest::Client::builder()
                .no_proxy()
                .redirect(reqwest::redirect::Policy::none())
                .timeout(std::time::Duration::from_secs(2))
                .build()?
                .get(format!("http://{address}/api/status"))
                .header("Host", "localhost")
                .send()
                .await?
                .error_for_status()?;
            let mut data = Vec::new();
            while let Some(part) = response.chunk().await? {
                ensure!(
                    data.len() + part.len() <= 1024 * 1024,
                    "Desktop status too large"
                );
                data.extend_from_slice(&part);
            }
            let value: serde_json::Value = serde_json::from_slice(&data)?;
            Ok::<_, anyhow::Error>(
                value["connections"]
                    .as_u64()
                    .context("missing connections")?
                    > 0,
            )
        }
        .await;
        Ok(status.unwrap_or(desktop))
    }
    pub fn view(&self) -> Result<AccessView> {
        self.transaction(now(), |state| {
            let config = Config::read(&self.peers)?;
            let mut nodes: std::collections::BTreeSet<_> = config
                .grants
                .keys()
                .chain(config.routes.keys())
                .chain(state.policy.peers.keys())
                .cloned()
                .collect();
            nodes.extend(crate::app::known::load(&self.peers).into_keys());
            if let Ok(roster) = agent_workspace_runtime::peers::roster::RosterStore::load(
                self.peers.with_file_name("models").join("roster.json"),
            ) && let Some(roster) = roster.current()
            {
                nodes.extend(roster.members.iter().map(|m| m.node_id.clone()));
            }
            nodes.remove(&config.node_id);
            Ok(AccessView {
                approvals_disabled: state.policy.approvals_disabled,
                peers: nodes
                    .into_iter()
                    .map(|node| PeerPolicy {
                        name: self.name(&node),
                        capabilities: Capability::ALL
                            .into_iter()
                            .map(|c| (c, state.policy.mode(&node, c)))
                            .collect(),
                        node,
                    })
                    .collect(),
                pending: state
                    .requests
                    .values()
                    .filter(|r| r.state == RequestState::Pending)
                    .cloned()
                    .collect(),
                approvals: state.approvals.values().cloned().collect(),
                sessions: state.sessions.values().cloned().collect(),
            })
        })
    }
    pub fn audit(
        &self,
        limit: usize,
        before: Option<u64>,
        node: Option<&str>,
        capability: Option<Capability>,
    ) -> Result<AuditView> {
        self.query(&AuditQuery {
            limit,
            before,
            node: node.map(str::to_owned),
            capability,
            ..Default::default()
        })
    }
    /// Newest first, across archived segments, verifying each segment and the links
    /// between those it reads.
    pub fn query(&self, query: &AuditQuery) -> Result<AuditView> {
        let _lock = config::lock_credentials(&self.path())?;
        let limit = query.limit.clamp(1, 10000);
        let mut history = audit::History::open(&self.peers.with_file_name("access-audit.jsonl"));
        let mut entries = Vec::new();
        let mut more = false;
        'segments: while let Some(segment) = history.next_segment()? {
            for entry in segment.into_iter().rev() {
                if query.matches(&entry) {
                    if entries.len() == limit {
                        more = true;
                        break 'segments;
                    }
                    entries.push(entry);
                }
            }
        }
        let next_before = more.then(|| entries.last().map(|e| e.index)).flatten();
        Ok(AuditView {
            entries,
            verified: history.broken.is_none(),
            broken_index: history.broken,
            next_before,
        })
    }
    /// The caller's mode, the time grant covering `capability`, and its last operations
    /// here: the context a reviewer sees.
    pub fn review_context(&self, node: &str, capability: Capability) -> DecisionContext {
        let (mode, grant_expires_at) = self
            .transaction(now(), |state| {
                let grant = state
                    .approvals
                    .values()
                    .filter(|a| {
                        a.from == node
                            && a.capability == capability
                            && a.scope == ApprovalScope::Until
                    })
                    .map(|a| a.expires_at.unwrap_or(u64::MAX))
                    .max();
                Ok((state.policy.mode(node, capability), grant))
            })
            .unwrap_or_default();
        let recent = self
            .query(&AuditQuery {
                limit: 5,
                node: Some(node.into()),
                category: Some("operations".into()),
                ..Default::default()
            })
            .map(|view| {
                view.entries
                    .into_iter()
                    .filter_map(|e| {
                        Some(RecentOperation {
                            at: e.at,
                            kind: e.operation.as_ref()?.kind.clone(),
                            summary: e.operation?.summary,
                            result: e.result,
                        })
                    })
                    .collect()
            })
            .unwrap_or_default();
        DecisionContext {
            mode,
            grant_expires_at: grant_expires_at.filter(|e| *e != u64::MAX),
            rules: vec![],
            recent,
        }
    }
    /// Grants `capabilities` to `node` for a while without waiting for a request. Remote
    /// updates, models and accounts are never part of a standing grant.
    pub fn grant(
        &self,
        node: &str,
        capabilities: &[Capability],
        scope: DurationScope,
    ) -> Result<Vec<Approval>> {
        ensure!(
            agent_workspace_runtime::protocol::valid_node_id(node),
            "invalid node ID"
        );
        ensure!(!capabilities.is_empty(), "choose what to allow");
        ensure!(scope != DurationScope::Session, "choose how long");
        ensure!(
            !capabilities.iter().any(|c| c.requires_approval()),
            "remote updates, models and accounts are approved one request at a time"
        );
        let at = now();
        self.transaction(at, |state| {
            let mut granted = Vec::new();
            for capability in capabilities {
                ensure!(
                    state.policy.mode(node, *capability) != Mode::Off,
                    "{capability} is off for this device; set it to Ask first"
                );
                let (scope_kind, expires_at) = scope_expiry(scope, at);
                let approval = Approval {
                    id: uuid::Uuid::new_v4().to_string(),
                    from: node.into(),
                    capability: *capability,
                    scope: scope_kind,
                    session_key: None,
                    expires_at,
                    approved_by: "local".into(),
                    approved_at: at,
                };
                self.event(
                    EventKind::Approved,
                    Some(node),
                    Some(*capability),
                    None,
                    Some(&approval.id),
                    &format!("grant:{}", scope_name(Some(scope))),
                    at,
                )?;
                state
                    .approvals
                    .insert(approval.id.clone(), approval.clone());
                granted.push(approval);
            }
            Ok(granted)
        })
    }
}
/// What the gateway knows about an operation when it asks for access.
#[derive(Default, Clone, Copy)]
pub struct Pending<'a> {
    pub detail: Option<&'a OperationDetail>,
    pub review: Option<&'a Review>,
}
#[derive(Clone, Copy)]
struct Refused<'a> {
    operation: Option<&'a Operation>,
    detail: Option<&'a OperationDetail>,
}
pub struct OperationRecord<'a> {
    pub node: &'a str,
    pub capability: Option<Capability>,
    pub operation: &'a Operation,
    pub basis: Option<&'a str>,
    pub result: &'a str,
    pub status: u16,
    pub transport: &'a str,
    pub detail: Option<OperationDetail>,
    pub review: Option<Review>,
}
/// Audit log filters. `category`: `operations` or `access`; `result`: `ok`, `blocked`
/// (refused, denied, rate limited) or `failed`; `q`: case-insensitive text search over
/// the device, operation, summary, command and paths.
#[derive(Default, Debug)]
pub struct AuditQuery {
    pub limit: usize,
    pub before: Option<u64>,
    pub node: Option<String>,
    pub capability: Option<Capability>,
    pub category: Option<String>,
    pub kind: Option<String>,
    pub risk: Option<Risk>,
    pub result: Option<String>,
    pub reviewed: bool,
    pub q: Option<String>,
}
impl AuditQuery {
    fn matches(&self, e: &AuditEvent) -> bool {
        let operation = e.event == EventKind::Operation;
        self.before.is_none_or(|b| e.index < b)
            && self.node.as_ref().is_none_or(|n| {
                e.from.as_ref() == Some(n) || e.remote.as_ref().is_some_and(|r| r.device == *n)
            })
            && self.capability.is_none_or(|c| e.capability == Some(c))
            && self.category.as_deref().is_none_or(|c| match c {
                "operations" => operation,
                "access" => !operation,
                _ => true,
            })
            && self.kind.as_ref().is_none_or(|k| {
                e.operation
                    .as_ref()
                    .is_some_and(|o| o.kind == *k || o.kind.starts_with(&format!("{k}.")))
            })
            && self
                .risk
                .is_none_or(|r| e.operation.as_ref().is_some_and(|o| o.risk == r))
            && self.result.as_deref().is_none_or(|r| match r {
                "ok" => operation && e.result == "ok",
                "failed" => operation && e.result == "failed",
                "blocked" => {
                    matches!(e.result.as_str(), "refused" | "rate_limited")
                        || matches!(e.event, EventKind::Refused | EventKind::Denied)
                }
                "approved" => {
                    e.event == EventKind::Approved
                        || (e.event == EventKind::RemoteDecision
                            && e.result.starts_with("approved"))
                }
                _ => true,
            })
            && (!self.reviewed || e.review.is_some())
            && self.q.as_deref().is_none_or(|q| {
                let q = q.to_lowercase();
                let mut text = format!(
                    "{} {} {} {}",
                    e.name.as_deref().unwrap_or(""),
                    e.from.as_deref().unwrap_or(""),
                    e.result,
                    e.basis.as_deref().unwrap_or("")
                );
                if let Some(o) = &e.operation {
                    text.push_str(&format!(" {} {}", o.kind, o.summary));
                }
                if let Some(r) = &e.remote {
                    text.push_str(&format!(
                        " {} {} {}",
                        r.device,
                        r.device_name.as_deref().unwrap_or(""),
                        r.assertion
                    ));
                }
                if let Some(d) = &e.detail {
                    text.push_str(&format!(
                        " {} {} {} {} {} {}",
                        d.argv.join(" "),
                        d.paths.join(" "),
                        d.cwd.as_deref().unwrap_or(""),
                        d.target.as_deref().unwrap_or(""),
                        d.url.as_deref().unwrap_or(""),
                        d.job.as_deref().unwrap_or("")
                    ));
                    for part in [&d.stdout_tail, &d.stderr_tail, &d.error, &d.space]
                        .into_iter()
                        .flatten()
                    {
                        text.push(' ');
                        text.push_str(part);
                    }
                }
                if let Some(r) = &e.review {
                    text.push_str(&format!(" {} {}", r.reason, r.labels.join(" ")));
                }
                text.to_lowercase().contains(&q)
            })
    }
}
fn scope_name(scope: Option<DurationScope>) -> String {
    scope
        .and_then(|s| serde_json::to_value(s).ok())
        .and_then(|v| v.as_str().map(str::to_owned))
        .unwrap_or_else(|| "session".into())
}
/// Local midnight after `at`, for "today".
fn midnight(at: u64) -> u64 {
    use chrono::{Duration, Local, TimeZone};
    Local
        .timestamp_opt(at as i64, 0)
        .single()
        .and_then(|t| {
            let next = t.date_naive().succ_opt()?.and_hms_opt(0, 0, 0)?;
            Local
                .from_local_datetime(&next)
                .earliest()
                .map(|n| n.timestamp() as u64)
        })
        .unwrap_or(at + Duration::hours(24).num_seconds() as u64)
        .max(at + 60)
}
fn scope_expiry(scope: DurationScope, at: u64) -> (ApprovalScope, Option<u64>) {
    match scope {
        DurationScope::Session => (ApprovalScope::Session, Some(at + 120)),
        DurationScope::Minutes30 => (ApprovalScope::Until, Some(at + 1800)),
        DurationScope::Hour1 => (ApprovalScope::Until, Some(at + 3600)),
        DurationScope::Hours8 => (ApprovalScope::Until, Some(at + 28800)),
        DurationScope::Today => (ApprovalScope::Until, Some(midnight(at))),
        DurationScope::Days7 => (ApprovalScope::Until, Some(at + 7 * 86400)),
        DurationScope::Always => (ApprovalScope::Until, None),
    }
}
pub struct Session {
    store: Store,
    session: ActiveSession,
    once: bool,
}
impl Session {
    pub fn bind_job(&self, id: &str) -> Result<()> {
        self.store.transaction(now(), |state| {
            ensure!(
                state.sessions.contains_key(&self.session.id),
                "session revoked"
            );
            let expires_at = state
                .approvals
                .get(&self.session.basis)
                .filter(|a| a.scope == ApprovalScope::Until)
                .and_then(|a| a.expires_at);
            if self.session.capability == Capability::Update
                && let Some(last) = state.shared_updates.get_mut(&self.session.from)
            {
                *last = Some(id.to_owned());
            }
            state.jobs.insert(
                format!("{}:{}:{id}", self.session.from, self.session.capability),
                JobAccess {
                    session: self.session.clone(),
                    expires_at,
                },
            );
            Ok(())
        })
    }
    pub async fn revoked(&self) {
        let mut interval = tokio::time::interval(std::time::Duration::from_millis(250));
        loop {
            interval.tick().await;
            if !self.valid() {
                return;
            }
        }
    }
    pub fn valid(&self) -> bool {
        self.store
            .transaction(now(), |s| {
                Ok(s.sessions.contains_key(&self.session.id)
                    && Store::decision(
                        s,
                        &self.session.from,
                        self.session.capability,
                        &self.session.session_key,
                        self.once,
                    )
                    .is_some())
            })
            .unwrap_or(false)
    }
}
impl Drop for Session {
    fn drop(&mut self) {
        let result = self.store.transaction(now(), |state| {
            if state.sessions.remove(&self.session.id).is_some() {
                self.store.end(state, &self.session, now())?;
            }
            Ok(())
        });
        if let Err(error) = result {
            eprintln!("end access session: {error:#}");
        }
    }
}

#[cfg(test)]
pub(crate) fn allow_fixture(peers: &Path, node: &str, capabilities: &[Capability]) {
    let store = Store::new(peers);
    store
        .change(
            node,
            capabilities.iter().map(|c| (*c, Mode::Allow)).collect(),
        )
        .unwrap();
    for capability in capabilities.iter().filter(|c| c.requires_approval()) {
        let Denied::ApprovalRequired { request_id, .. } =
            store.authorize(node, *capability, "fixture").unwrap_err()
        else {
            panic!("approval required");
        };
        store
            .decide(
                &request_id,
                DecideRequest {
                    decision: ApprovalDecision::Approve,
                    scope: Some(DurationScope::Hours8),
                },
            )
            .unwrap();
    }
}
