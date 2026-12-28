use super::*;
use crate::access::{Capability, Operation, OperationDetail, Review, Risk, Store};
use sha2::{Digest, Sha256};
use std::sync::{LazyLock, Mutex};

/// The access key a handler re-checks when it starts its session, and whether the
/// operation needs a one-time approval (see `Operation::confirm`).
#[derive(Clone)]
pub(super) struct AccessKey(pub String, pub bool);
pub(super) fn store(app: &App) -> Store {
    Store::new(&app.path)
}
pub(super) fn begin(
    app: &App,
    caller: &Caller,
    capability: Capability,
    key: &AccessKey,
) -> Result<crate::access::Session, Failure> {
    store(app)
        .start_for(&caller.node, capability, &key.0, key.1)
        .map_err(|_| failure(StatusCode::FORBIDDEN, "access changed before session start"))
}
pub(super) async fn request_state(
    State(app): State<App>,
    Extension(caller): Extension<Caller>,
    Path(id): Path<String>,
) -> Result<Json<Value>, Failure> {
    store(&app)
        .request(&id, &caller.node)
        .map_err(|_| failure(StatusCode::SERVICE_UNAVAILABLE, "access store unavailable"))?
        .map(|r| Json(json!(r)))
        .ok_or_else(|| failure(StatusCode::NOT_FOUND, "unknown access request"))
}
/// Only the owner's other devices, over the verified end-to-end channel, see or decide
/// requests waiting here. Everything else is checked by the store, which stays the
/// enforcer.
fn owner_channel(caller: &Caller, encrypted: bool) -> Result<(), Failure> {
    if !encrypted || !caller.grant.peer.as_ref().is_some_and(|p| p.verified) {
        return Err(failure(
            StatusCode::FORBIDDEN,
            "verified end-to-end owner channel required",
        ));
    }
    Ok(())
}
fn remote_refusal(refusal: crate::access::remote::Refusal) -> Failure {
    use crate::access::remote::Refusal;
    let status = match &refusal {
        Refusal::NotOwner | Refusal::Disabled => StatusCode::FORBIDDEN,
        Refusal::WrongCode { .. } => StatusCode::UNAUTHORIZED,
        Refusal::Locked { .. } => StatusCode::LOCKED,
        Refusal::NoRecovery | Refusal::Invalid(_) => StatusCode::CONFLICT,
        Refusal::Unavailable(_) => StatusCode::SERVICE_UNAVAILABLE,
    };
    let mut body = json!({"error": "remote_approval_refused", "reason": refusal.code()});
    match refusal {
        Refusal::WrongCode { left } => body["left"] = json!(left),
        Refusal::Locked { until } => body["until"] = json!(until),
        _ => {}
    }
    (status, Json(body))
}
pub(super) async fn remote_pending(
    State(app): State<App>,
    Extension(caller): Extension<Caller>,
    encrypted: Option<Extension<Encrypted>>,
) -> Result<Json<Value>, Failure> {
    owner_channel(&caller, encrypted.is_some())?;
    let list = tokio::task::spawn_blocking(move || store(&app).remote_pending(&caller.node))
        .await
        .map_err(|_| failure(StatusCode::SERVICE_UNAVAILABLE, "access store unavailable"))?
        .map_err(remote_refusal)?;
    Ok(Json(json!(list)))
}
pub(super) async fn remote_decide(
    State(app): State<App>,
    Extension(caller): Extension<Caller>,
    encrypted: Option<Extension<Encrypted>>,
    body: axum::body::Bytes,
) -> Result<Json<Value>, Failure> {
    owner_channel(&caller, encrypted.is_some())?;
    if body.len() > 16 << 10 {
        return Err(failure(
            StatusCode::PAYLOAD_TOO_LARGE,
            "assertion too large",
        ));
    }
    let assertion: cranibox_contracts::access::RemoteApproval = serde_json::from_slice(&body)
        .map_err(|_| failure(StatusCode::BAD_REQUEST, "invalid remote approval"))?;
    let request =
        tokio::task::spawn_blocking(move || store(&app).decide_remote(&caller.node, &assertion))
            .await
            .map_err(|_| failure(StatusCode::SERVICE_UNAVAILABLE, "access store unavailable"))?
            .map_err(remote_refusal)?;
    Ok(Json(json!(request)))
}
/// `None` for a per-node route that names no capability.
fn capabilities(path: &str) -> Option<Vec<Capability>> {
    use Capability::*;
    let segments: Vec<_> = path.trim_start_matches('/').split('/').collect();
    let Some(first) = segments.first() else {
        return Some(vec![]);
    };
    if *first == "jobs" {
        return Some(vec![Exec]);
    }
    if *first != "nodes" || segments.len() < 3 {
        return Some(vec![]);
    }
    Some(match segments[2] {
        // The exchange handler requires its own per-credential grants, even for owners.
        "exchange" if segments.len() == 3 => vec![],
        "terminal" => vec![Terminals],
        "exec" | "executions" | "files" => vec![Exec],
        "projects" => {
            if segments
                .get(3)
                .is_some_and(|s| matches!(*s, "export" | "import" | "transfer" | "copy-status"))
            {
                vec![Projects, Exec]
            } else {
                vec![Projects]
            }
        }
        "desktop" => vec![Desktop],
        "forward" => vec![PortForward],
        "computer" => vec![Computer],
        "browser" => vec![Browser],
        "update" => vec![Update],
        // Stopping or starting a space is container control on this device.
        "spaces" if segments.get(3) == Some(&"control") => vec![Spaces, Exec],
        "spaces" => vec![Spaces],
        "activity" => vec![Activity],
        "messages" | "tasks" | "agent-sessions" => vec![Messages],
        "llm" => vec![Llm],
        // The signed member directory is transport control data. Its handler still
        // requires a verified encrypted owner channel; account records remain gated.
        "vault" if segments.len() == 4 && segments[3] == "roster" => vec![],
        "vault" => vec![Vault],
        _ => return None,
    })
}
/// Remote operations a peer may start per minute before this device answers 429. Bounds
/// how fast a misbehaving peer can push older entries out of the audit log.
const OPERATIONS_PER_MINUTE: u32 = 240;
/// List and status reads are polled constantly; the log keeps one per peer and kind per
/// minute and counts the rest in `repeats`. Content reads are logged one by one.
const POLL_EVERY: u64 = 60;
/// Refusals of the same operation are logged once per minute.
const REFUSAL_EVERY: u64 = 60;
static RECENT: LazyLock<Mutex<std::collections::HashMap<String, (u64, u32)>>> =
    LazyLock::new(Default::default);
static RATE: LazyLock<Mutex<std::collections::HashMap<String, (u64, u32)>>> =
    LazyLock::new(Default::default);
/// `Some(skipped since the last entry)` when this one should be written.
fn due(key: String, every: u64) -> Option<u32> {
    let now = crate::access::now();
    let mut recent = RECENT.lock().unwrap_or_else(|e| e.into_inner());
    if recent.len() > 4096 {
        recent.retain(|_, (at, _)| now.saturating_sub(*at) < every);
    }
    match recent.get_mut(&key) {
        Some((at, skipped)) if now.saturating_sub(*at) < every => {
            *skipped = skipped.saturating_add(1);
            None
        }
        Some((at, skipped)) => {
            *at = now;
            Some(std::mem::take(skipped))
        }
        None => {
            recent.insert(key, (now, 0));
            Some(0)
        }
    }
}
/// Reads that only list or report state, which clients poll.
fn polling(operation: &Operation) -> bool {
    operation.risk == Risk::Read
        && !matches!(
            operation.kind.as_str(),
            "files.read" | "exec.run" | "projects.sync"
        )
}
/// Counts one non-read operation; false once the peer is over its per-minute budget.
fn within_rate(node: &str) -> bool {
    let minute = crate::access::now() / 60;
    let mut rate = RATE.lock().unwrap_or_else(|e| e.into_inner());
    rate.retain(|_, (m, _)| *m == minute);
    let entry = rate.entry(node.to_owned()).or_insert((minute, 0));
    entry.1 += 1;
    entry.1 <= OPERATIONS_PER_MINUTE
}
struct Recorder {
    store: Store,
    node: String,
    capability: Option<Capability>,
    operation: Option<Operation>,
    detail: OperationDetail,
    review: Option<Review>,
    transport: &'static str,
}
/// The job an accepted `exec` started, for its log entry.
#[derive(Clone)]
pub(super) struct StartedJob(pub String);
impl Recorder {
    /// Writes the outcome to the target's audit chain. Reads and repeated refusals are
    /// coalesced so polling cannot flood the log.
    async fn finish(self, basis: Option<String>, status: u16, error: Option<String>) {
        let Some(operation) = self.operation else {
            return;
        };
        let mut detail = self.detail;
        let result = match status {
            0..400 => "ok",
            403 => "refused",
            429 => "rate_limited",
            _ => "failed",
        };
        let coalesce = if result == "refused" || result == "rate_limited" {
            Some(REFUSAL_EVERY)
        } else if polling(&operation) {
            Some(POLL_EVERY)
        } else {
            None
        };
        if let Some(every) = coalesce {
            match due(format!("{}:{}:{result}", self.node, operation.kind), every) {
                None => return,
                Some(skipped) => detail.repeats = (skipped > 0).then_some(skipped),
            }
        }
        if result != "ok" && detail.error.is_none() {
            detail.error = error;
        }
        let (store, node, capability, transport, review) = (
            self.store,
            self.node,
            self.capability,
            self.transport,
            self.review,
        );
        let written = tokio::task::spawn_blocking(move || {
            store.record(crate::access::OperationRecord {
                node: &node,
                capability,
                operation: &operation,
                basis: basis.as_deref(),
                result,
                status,
                transport,
                detail: Some(detail),
                review,
            })
        })
        .await;
        if !matches!(written, Ok(Ok(()))) {
            eprintln!("record remote operation: {written:?}");
        }
    }
}
pub(super) async fn enforce(State(app): State<App>, request: Request, next: Next) -> Response {
    let Some(caller) = request.extensions().get::<Caller>().cloned() else {
        return StatusCode::UNAUTHORIZED.into_response();
    };
    let route = request
        .extensions()
        .get::<axum::extract::MatchedPath>()
        .map(|p| {
            p.as_str()
                .strip_prefix("/api/v1/mesh")
                .unwrap_or(p.as_str())
                .to_owned()
        });
    let mut recorder = Recorder {
        store: store(&app),
        node: caller.node.clone(),
        capability: None,
        operation: None,
        detail: OperationDetail::default(),
        review: None,
        transport: if request.extensions().get::<Encrypted>().is_some() {
            "e2e"
        } else {
            "bearer"
        },
    };
    let response = guarded(&app, caller, route, request, next, &mut recorder).await;
    let status = response.status().as_u16();
    let basis = response.extensions().get::<Basis>().map(|b| b.0.clone());
    if let Some(job) = response.extensions().get::<StartedJob>() {
        recorder.detail.job = Some(job.0.clone());
    }
    let error = response
        .extensions()
        .get::<Refusal>()
        .map(|r| r.0.clone())
        .or_else(|| (status >= 400).then(|| reason(status)));
    recorder.finish(basis, status, error).await;
    response
}
#[derive(Clone)]
struct Basis(String);
/// Why the gateway refused, for the log entry.
#[derive(Clone)]
struct Refusal(String);
fn reason(status: u16) -> String {
    StatusCode::from_u16(status)
        .ok()
        .and_then(|s| s.canonical_reason())
        .unwrap_or("error")
        .to_owned()
}
fn refused(status: StatusCode, message: &str) -> Response {
    let mut response = failure(status, message).into_response();
    response.extensions_mut().insert(Refusal(message.into()));
    response
}
async fn guarded(
    app: &App,
    caller: Caller,
    route_name: Option<String>,
    mut request: Request,
    next: Next,
    recorder: &mut Recorder,
) -> Response {
    let app = app.clone();
    let uri = request
        .extensions()
        .get::<axum::extract::OriginalUri>()
        .map(|u| &u.0)
        .unwrap_or_else(|| request.uri());
    let path = uri
        .path()
        .strip_prefix("/api/v1/mesh")
        .unwrap_or(uri.path())
        .to_owned();
    // Fail closed: a new per-node route must name its capability in `capabilities`.
    // Use the concrete path so only /vault/roster is control traffic, never the
    // entire /vault/{*rest} mount or another descendant of it.
    let Some(mut caps) = capabilities(&path) else {
        return failure(StatusCode::FORBIDDEN, "route has no access capability").into_response();
    };
    // Another node's path is not served here; say so before checking access.
    if let ["nodes", node, ..] = path.trim_start_matches('/').split('/').collect::<Vec<_>>()[..]
        && node != app.node
    {
        return failure(StatusCode::NOT_FOUND, "target is not this node").into_response();
    }
    if caps.is_empty() {
        return next.run(request).await;
    }
    // For forwarding the port and action are both path parameters. The operation
    // descriptor retains only the numeric port, never the listener nonce.
    let route_name = if caps[0] == Capability::PortForward {
        path.clone()
    } else {
        route_name.unwrap_or_else(|| path.clone())
    };
    let method = request.method().as_str().to_owned();
    recorder.capability = Some(caps[0]);
    // Until the body is read, describe the call from its route alone.
    recorder.operation =
        crate::access::operations::describe(&method, &route_name, &BTreeMap::new(), &Value::Null);

    for capability in &caps {
        if !crate::access::granted(&caller.grant.permissions, *capability) {
            return failure(
                StatusCode::FORBIDDEN,
                "capability not granted by target node",
            )
            .into_response();
        }
    }
    let segments: Vec<_> = path.trim_start_matches('/').split('/').collect();
    let mut delegated_install = false;
    if caps[0] == Capability::Update {
        let encrypted = request.extensions().get::<Encrypted>().is_some();
        match update::scope(&app, &caller, encrypted) {
            Err(error) => return error.into_response(),
            Ok(update::Scope::Owner) => {}
            Ok(update::Scope::Delegated) => match (segments.as_slice(), method.as_str()) {
                (["nodes", _, "update"], "GET") => {}
                (["nodes", _, "update"], "POST") => delegated_install = true,
                (["nodes", _, "update", id], "GET") if update::own_job(&app, &caller, id) => {}
                _ => return update::owner_required().into_response(),
            },
        }
    }
    if caps
        .iter()
        .any(|c| matches!(c, Capability::Llm | Capability::Vault))
    {
        use cranibox_contracts::roster::RosterView;
        let roster = agent_workspace_runtime::peers::roster::RosterStore::load(
            app.path.with_file_name("models").join("roster.json"),
        );
        if request.extensions().get::<Encrypted>().is_none()
            || !caller.grant.peer.as_ref().is_some_and(|p| p.verified)
        {
            return failure(
                StatusCode::FORBIDDEN,
                "verified end-to-end owner channel required",
            )
            .into_response();
        }
        if !roster.is_ok_and(|r| r.is_owner_node(&app.node) && r.is_owner_node(&caller.node)) {
            return failure(StatusCode::FORBIDDEN, "owner roster membership required")
                .into_response();
        }
    }
    let job = match segments.as_slice() {
        ["jobs", id] if request.method() == axum::http::Method::GET => Some(*id),
        ["jobs", id, "cancel"] => Some(*id),
        ["nodes", _, "update", id] if request.method() == axum::http::Method::GET => Some(*id),
        _ => None,
    };
    if let Some(id) = job {
        // Status polls fold into the job's own entries; a cancel is logged.
        if request.method() == axum::http::Method::GET {
            recorder.operation = None;
        } else {
            recorder.detail.job = Some(id.chars().take(64).collect());
        }
        match store(&app).job_decision(&caller.node, caps[0], id) {
            Ok(Some(decision)) => {
                let mut response = next.run(request).await;
                response.extensions_mut().insert(Basis(decision.basis));
                return response;
            }
            Ok(None) => {}
            Err(_) => return StatusCode::SERVICE_UNAVAILABLE.into_response(),
        }
    }
    // Read only a bounded body; a digest binds approval to this operation, never to its secrets.
    let (parts, body) = request.into_parts();
    let bytes = match axum::body::to_bytes(
        body,
        agent_workspace_runtime::peers::files::MAX_WIRE.max(32 * 1024 * 1024),
    )
    .await
    {
        Ok(b) => b,
        Err(_) => return StatusCode::PAYLOAD_TOO_LARGE.into_response(),
    };
    if delegated_install
        && !serde_json::from_slice::<update::Start>(&bytes).is_ok_and(|s| s.online_upgrade())
    {
        return update::owner_required().into_response();
    }
    let value: Value = serde_json::from_slice(&bytes).unwrap_or(Value::Null);
    if caps[0] == Capability::Projects && value["operation"] == "bind" {
        if let Err(error) = check_permission(&caller, true) {
            return error.into_response();
        }
        caps.push(Capability::Terminals);
    }
    let query: BTreeMap<_, _> =
        url::form_urlencoded::parse(parts.uri.query().unwrap_or_default().as_bytes())
            .into_owned()
            .collect();
    recorder.operation = crate::access::operations::describe(&method, &route_name, &query, &value);
    recorder.detail = crate::access::operations::detail(
        recorder.operation.as_ref().map_or("", |o| o.kind.as_str()),
        &query,
        &value,
    );
    if recorder
        .operation
        .as_ref()
        .is_some_and(|o| o.risk != Risk::Read)
        && !within_rate(&caller.node)
    {
        return refused(
            StatusCode::TOO_MANY_REQUESTS,
            "too many remote operations; try again in a minute",
        );
    }
    // A second opinion on operations a grant would otherwise let through silently.
    recorder.review = review(&app, &caller.node, caps[0], recorder).await;
    let once = recorder.operation.as_ref().is_some_and(|o| o.confirm)
        || crate::access::decision::escalates(recorder.review.as_ref());
    // Lease follow-up calls use the key authorized for the acquire request. An unknown or
    // foreign lease is authorized like any other call; the handler then refuses it.
    let lease_key = if caps[0] == Capability::Computer
        && let Some(id) = value["lease"].as_str()
    {
        app.computer
            .lock()
            .await
            .as_ref()
            .filter(|l| l.access_owner(&caller, id))
            .map(|l| l.access_key().to_owned())
    } else {
        None
    };
    // The control connection and all data connections belong to one approved
    // listener, bound to the same authenticated peer, target port and nonce.
    let key = if caps[0] == Capability::PortForward {
        path.rsplit_once('/')
            .map_or(&path[..], |(prefix, _)| prefix)
            .to_owned()
    } else if caps[0] == Capability::Terminals && path.ends_with("/ws") {
        query.get("session").cloned().unwrap_or_default()
    } else if let Some(key) = lease_key.clone() {
        key
    } else if caps[0] == Capability::Desktop
        && (path.ends_with("/desktop/page") || path.ends_with("/desktop/udp"))
    {
        // One desktop viewer opens parallel HTTP page connections plus a WebRTC UDP bridge.
        format!("desktop-page:{}", app.node)
    } else {
        let nonce = query
            .get("access_session")
            .map(String::as_str)
            .or_else(|| {
                parts
                    .headers
                    .get("idempotency-key")
                    .and_then(|h| h.to_str().ok())
            })
            .unwrap_or("");
        let mut digest = Sha256::new();
        digest.update(format!(
            "{}:{path}:{}:{nonce}:",
            parts.method,
            parts.uri.query().unwrap_or_default()
        ));
        digest.update(&bytes);
        format!("{:x}", digest.finalize())
    };
    let unattended = crate::access::unattended(recorder.operation.as_ref());
    let mut basis = None;
    for capability in &caps {
        match store(&app).authorize_for(
            &caller.node,
            *capability,
            &key,
            recorder.operation.as_ref(),
            crate::access::Pending {
                detail: Some(&recorder.detail),
                review: recorder.review.as_ref(),
            },
        ) {
            Ok(decision) => {
                // Every few seconds, for every device: the log is for what people and
                // agents do, so these are not written to it.
                if unattended {
                    recorder.operation = None;
                }
                basis.get_or_insert(decision.basis);
            }
            Err(e) => {
                if matches!(e, crate::access::Denied::ApprovalRequired { .. }) {
                    // The request_created entry already names the operation.
                    recorder.operation = None;
                }
                let message = match &e {
                    crate::access::Denied::Off { .. } => "capability_off",
                    crate::access::Denied::ApprovalRequired { .. } => "approval_required",
                    crate::access::Denied::Cooldown { .. } => "approval_cooldown",
                    crate::access::Denied::Unavailable(_) => "access_store_unavailable",
                }
                .to_owned();
                let mut response = e.response().into_response();
                response.extensions_mut().insert(Refusal(message));
                return response;
            }
        }
    }
    request = Request::from_parts(parts, Body::from(bytes));
    request
        .extensions_mut()
        .insert(AccessKey(key.clone(), once));
    // Streaming handlers transfer the guard to their actual transport/job/lease.
    let held = caps[0] == Capability::PortForward
        || path.ends_with("/ws")
        || path.ends_with("/desktop/page")
        || path.ends_with("/desktop/udp")
        || path.ends_with("/llm/stream")
        || path.ends_with("/exec")
        || lease_key.is_some()
        || (caps[0] == Capability::Computer && value["operation"] == "acquire")
        || (caps[0] == Capability::Update && request.method() == axum::http::Method::POST);
    let mut guards = Vec::new();
    // An unattended read holds no session: there is no approval it could outlive.
    if !held && !unattended {
        for capability in caps {
            match store(&app).start_for(&caller.node, capability, &key, once) {
                Ok(g) => guards.push(g),
                Err(_) => {
                    return failure(StatusCode::FORBIDDEN, "access changed before use")
                        .into_response();
                }
            }
        }
    }
    let mut response = next.run(request).await;
    if let Some(basis) = basis {
        response.extensions_mut().insert(Basis(basis));
    }
    if guards.is_empty() || !path.contains("/llm/") {
        return response;
    }
    let (parts, body) = response.into_parts();
    let stream = futures_util::stream::unfold(
        (body.into_data_stream(), guards),
        |(mut body, guards)| async move {
            use futures_util::StreamExt;
            let mut check = tokio::time::interval(Duration::from_millis(250));
            loop {
                tokio::select! {
                    biased;
                    _ = check.tick() => if guards.iter().any(|g| !g.valid()) { return None; },
                    chunk = body.next() => return chunk.map(|c| (c, (body, guards))),
                }
            }
        },
    );
    Response::from_parts(parts, Body::from_stream(stream))
}
/// Asks the configured reviewer about a reviewable operation the caller may already be
/// allowed to run. `None` with the rules-only backend, when the capability is off, or
/// for operations that are reads, always confirmed, or never covered by a grant.
async fn review(
    app: &App,
    node: &str,
    capability: Capability,
    recorder: &Recorder,
) -> Option<Review> {
    use crate::access::decision;
    use cranibox_contracts::access::{DecisionCaller, DecisionRequest, Mode, ReviewBackend};
    let operation = recorder.operation.as_ref()?;
    if !decision::reviewable(operation) {
        return None;
    }
    let store = store(app);
    if store.approvals_disabled().unwrap_or(false) {
        return None;
    }
    let settings = store.review_settings();
    if settings.backend == ReviewBackend::Rules {
        return None;
    }
    let (context, key, name, owner) = {
        let node = node.to_owned();
        let roster = app.path.with_file_name("models").join("roster.json");
        tokio::task::spawn_blocking(move || {
            let context = store.review_context(&node, capability);
            let owner = agent_workspace_runtime::peers::roster::RosterStore::load(roster)
                .is_ok_and(|r| {
                    use cranibox_contracts::roster::RosterView;
                    r.is_owner_node(&node)
                });
            (context, store.review_key(), store.name(&node), owner)
        })
        .await
        .ok()?
    };
    if context.mode == Mode::Off {
        return None;
    }
    let request = DecisionRequest {
        version: 1,
        caller: DecisionCaller {
            node: node.into(),
            name,
            owner,
        },
        capability,
        operation: operation.clone(),
        detail: recorder.detail.clone(),
        context,
    };
    let reviewer = decision::reviewer(&settings, key, None);
    decision::review(&settings, reviewer, &request).await
}
#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn stopping_or_starting_a_space_needs_exec_as_well_as_the_space_list() {
        use Capability::*;
        assert_eq!(capabilities("/nodes/node-a/spaces"), Some(vec![Spaces]));
        assert_eq!(
            capabilities("/nodes/node-a/spaces/control"),
            Some(vec![Spaces, Exec])
        );
        assert_eq!(capabilities("/nodes/node-a/vault/roster"), Some(vec![]));
        assert_eq!(capabilities("/nodes/node-a/vault/pull"), Some(vec![Vault]));
        assert_eq!(
            capabilities("/nodes/node-a/vault/roster/extra"),
            Some(vec![Vault])
        );
    }
}
