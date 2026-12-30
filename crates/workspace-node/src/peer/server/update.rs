//! Remote update over a verified channel. A delegated manager can request an
//! online upgrade. Peer packages and rollback remain owner-only.
use super::*;
use crate::update::{
    direct,
    manager::{Updater, default_entry_package},
    npm::{Registries, UpdateSource},
};
use axum::extract::Json as BodyJson;
use cranibox_contracts::roster::RosterView;
use serde::Deserialize;

#[derive(Clone, Copy, PartialEq, Eq)]
pub(super) enum Scope {
    Owner,
    Delegated,
}

/// Called by the gateway before creating an approval and again at use.
pub(super) fn scope(app: &App, caller: &Caller, encrypted: bool) -> Result<Scope, Failure> {
    if !encrypted || !caller.grant.peer.as_ref().is_some_and(|p| p.verified) {
        return Err(failure(
            StatusCode::FORBIDDEN,
            "verified end-to-end owner channel required",
        ));
    }
    let roster = agent_workspace_runtime::peers::roster::RosterStore::load(
        app.path.with_file_name("models").join("roster.json"),
    )
    .map_err(|_| failure(StatusCode::FORBIDDEN, "owner roster membership required"))?;
    if roster.is_owner_node(&app.node) {
        if roster.is_owner_node(&caller.node) {
            return Ok(Scope::Owner);
        }
        if access::store(app).shared_update(&caller.node, &caller.grant.credential, None) {
            return Ok(Scope::Delegated);
        }
    }
    Err(failure(
        StatusCode::FORBIDDEN,
        "owner roster membership required or remote updates must be delegated on this device",
    ))
}

pub(super) fn own_job(app: &App, caller: &Caller, id: &str) -> bool {
    access::store(app).shared_update(&caller.node, &caller.grant.credential, Some(id))
}

fn updater(app: &App, node: &str, source: UpdateSource) -> Result<Updater, Failure> {
    check_target(app, node)?;
    let root = crate::update::runtime_root(app.path.parent().unwrap_or(&app.path));
    let registries = Registries::for_source(source).map_err(|_| {
        failure(
            StatusCode::SERVICE_UNAVAILABLE,
            "update service unavailable",
        )
    })?;
    Ok(Updater::new(root, registries, default_entry_package())
        .remote(access::store(app))
        .with_terminal_state(app.path.parent().unwrap_or(&app.path).to_owned()))
}

fn unavailable(error: anyhow::Error) -> Failure {
    failure(StatusCode::SERVICE_UNAVAILABLE, &format!("{error:#}"))
}

pub(super) async fn read(
    State(app): State<App>,
    Extension(caller): Extension<Caller>,
    encrypted: Option<Extension<Encrypted>>,
    Path(node): Path<String>,
    axum::extract::Query(query): axum::extract::Query<Check>,
) -> Result<Json<Value>, Failure> {
    let scope = scope(&app, &caller, encrypted.is_some())?;
    let updater = updater(&app, &node, query.source)?;
    let mut snapshot = updater
        .snapshot(
            &app.node,
            crate::update::product_version(),
            query.check == 1,
        )
        .await
        .map_err(unavailable)?;
    snapshot["remote_full"] = json!(
        snapshot["shell"]["can_install"] == true
            && (cfg!(target_os = "android")
                || std::env::var_os("CRANIBOX_RUNTIME_MANAGED").is_some())
    );
    if scope == Scope::Delegated {
        snapshot["delegated"] = json!(true);
        if !snapshot["status"]["id"]
            .as_str()
            .is_some_and(|id| own_job(&app, &caller, id))
        {
            snapshot["status"] = Value::Null;
        }
    } else {
        let keys = direct::key_ids();
        snapshot["direct_key"] = json!(keys.first());
        snapshot["direct_keys"] = json!(keys);
        snapshot["direct_platform"] = json!(direct::platform());
    }
    Ok(Json(snapshot))
}

#[derive(Deserialize, Default)]
pub(super) struct Check {
    #[serde(default)]
    check: u8,
    #[serde(default)]
    source: UpdateSource,
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
pub(super) struct Start {
    spec: String,
    #[serde(default)]
    force: bool,
    #[serde(default)]
    full: bool,
    #[serde(default)]
    release: Option<direct::Envelope>,
    #[serde(default)]
    source: UpdateSource,
}

impl Start {
    pub(super) fn online_upgrade(&self) -> bool {
        !self.force && self.release.is_none() && crate::update::valid_spec(self.spec.trim())
    }
}

pub(super) fn owner_required() -> Failure {
    failure(
        StatusCode::FORBIDDEN,
        "owner roster membership required for this update operation",
    )
}

pub(super) async fn package(
    State(app): State<App>,
    Extension(caller): Extension<Caller>,
    encrypted: Option<Extension<Encrypted>>,
    Path((node, platform, version, kind, index)): Path<(String, String, String, String, u64)>,
) -> Result<Json<Value>, Failure> {
    check_target(&app, &node)?;
    if scope(&app, &caller, encrypted.is_some())? != Scope::Owner {
        return Err(owner_required());
    }
    let root = crate::update::runtime_root(app.path.parent().unwrap_or(&app.path));
    let chunk = tokio::task::spawn_blocking(move || {
        direct::chunk(&root, &platform, &version, &kind, index)
    })
    .await
    .map_err(|_| failure(StatusCode::SERVICE_UNAVAILABLE, "Exporter unavailable"))?
    .map_err(|_| failure(StatusCode::NOT_FOUND, "Signed release not available"))?;
    Ok(Json(chunk))
}

pub(super) async fn start(
    State(app): State<App>,
    Extension(access_key): Extension<access::AccessKey>,
    Extension(caller): Extension<Caller>,
    encrypted: Option<Extension<Encrypted>>,
    Path(node): Path<String>,
    BodyJson(body): BodyJson<Start>,
) -> Result<(StatusCode, Json<Value>), Failure> {
    if scope(&app, &caller, encrypted.is_some())? == Scope::Delegated && !body.online_upgrade() {
        return Err(owner_required());
    }
    let updater = updater(&app, &node, body.source)?;
    if body.release.is_some() && body.source != UpdateSource::Auto {
        return Err(failure(
            StatusCode::BAD_REQUEST,
            "Peer packages cannot use an online source",
        ));
    }
    let spec = body.spec.trim().to_owned();
    if !crate::update::valid_spec(&spec) {
        return Err(failure(
            StatusCode::BAD_REQUEST,
            "spec must be a version or a dist-tag",
        ));
    }
    let updater = if let Some(release) = body.release {
        if body.full
            && crate::update::desktop::shell_info()
                .and_then(|s| s.version)
                .and_then(|s| crate::update::version::Version::parse(&s).ok())
                .zip(crate::update::version::Version::parse(&spec).ok())
                .is_some_and(|(current, next)| current > next)
        {
            return Err(failure(StatusCode::CONFLICT, "Refusing desktop downgrade"));
        }
        if body.force {
            return Err(failure(
                StatusCode::BAD_REQUEST,
                "Force is unavailable for peer packages",
            ));
        }
        let source = direct::Source::new(
            app.path.clone(),
            caller.node.clone(),
            release,
            &spec,
            body.full,
            &default_entry_package(),
        )
        .map_err(|e| failure(StatusCode::BAD_REQUEST, &e.to_string()))?;
        updater.direct(source)
    } else {
        updater
    };
    let info = updater.info().map_err(unavailable)?;
    if !info.can_update {
        return Err(failure(
            StatusCode::CONFLICT,
            &format!(
                "this node cannot update itself: {}",
                info.reasons.join("; ")
            ),
        ));
    }
    updater
        .require_idle()
        .await
        .map_err(|e| failure(StatusCode::CONFLICT, &e.to_string()))?;
    let access = access::begin(
        &app,
        &caller,
        crate::access::Capability::Update,
        &access_key,
    )?;
    let conflict = |e: anyhow::Error| failure(StatusCode::CONFLICT, &format!("{e:#}"));
    let (id, task): (_, std::pin::Pin<Box<dyn Future<Output = ()> + Send>>) = if body.full {
        if !cfg!(target_os = "android") && std::env::var_os("CRANIBOX_RUNTIME_MANAGED").is_none() {
            return Err(failure(StatusCode::CONFLICT, "Desktop launcher required"));
        }
        let shell = crate::update::desktop::installer().map_err(conflict)?;
        let (id, task) = updater
            .start_full(spec, body.force, shell)
            .map_err(conflict)?;
        (id, Box::pin(task))
    } else {
        let (id, task) = updater.start(spec, body.force).map_err(conflict)?;
        (id, Box::pin(task))
    };
    access.bind_job(&id).map_err(unavailable)?;
    app.tasks.lock().await.spawn(async move {
        tokio::select! {
            _ = task => {},
            _ = access.revoked() => {},
        }
    });
    Ok((StatusCode::ACCEPTED, Json(json!({"id": id}))))
}

pub(super) async fn progress(
    State(app): State<App>,
    Extension(caller): Extension<Caller>,
    encrypted: Option<Extension<Encrypted>>,
    Path((node, id)): Path<(String, String)>,
) -> Result<Json<Value>, Failure> {
    if scope(&app, &caller, encrypted.is_some())? == Scope::Delegated
        && !own_job(&app, &caller, &id)
    {
        return Err(owner_required());
    }
    let updater = updater(&app, &node, UpdateSource::Auto)?;
    match updater.status().map_err(unavailable)? {
        Some(status) if status.id == id => Ok(Json(json!(status))),
        _ => Err(failure(StatusCode::NOT_FOUND, "unknown update id")),
    }
}

pub(super) async fn rollback(
    State(app): State<App>,
    Extension(access_key): Extension<access::AccessKey>,
    Extension(caller): Extension<Caller>,
    encrypted: Option<Extension<Encrypted>>,
    Path(node): Path<String>,
) -> Result<Json<Value>, Failure> {
    if scope(&app, &caller, encrypted.is_some())? != Scope::Owner {
        return Err(owner_required());
    }
    let updater = updater(&app, &node, UpdateSource::Auto)?;
    updater
        .require_idle()
        .await
        .map_err(|e| failure(StatusCode::CONFLICT, &e.to_string()))?;
    let _access = access::begin(
        &app,
        &caller,
        crate::access::Capability::Update,
        &access_key,
    )?;
    let status = updater
        .rollback()
        .map_err(|e| failure(StatusCode::CONFLICT, &format!("{e:#}")))?;
    app.tasks
        .lock()
        .await
        .spawn(crate::update::restart_after_response());
    Ok(Json(json!(status)))
}

#[cfg(test)]
mod tests {
    use super::*;
    use agent_workspace_runtime::peers::{
        config::{Permissions, Pinned},
        roster::{OwnerKey, RosterStore},
    };
    use cranibox_contracts::roster::{Role, RosterMember};
    use tower::ServiceExt;

    const TEST: &str = "peer::server::update::tests::mesh_check_keeps_status_on_registry_failure";

    #[tokio::test]
    async fn mesh_check_keeps_status_on_registry_failure() {
        if !crate::update::npm::tests::host_has_npm_package() {
            return;
        }
        let Ok(root) = std::env::var("CRANIBOX_MESH_CHECK_TEST_ROOT") else {
            use crate::update::npm::tests::{packument, serve_body};
            let root = tempfile::tempdir().unwrap();
            let good = serve_body(StatusCode::OK, serde_json::to_vec(&packument()).unwrap()).await;
            let down = serve_body(StatusCode::SERVICE_UNAVAILABLE, Vec::new()).await;
            for (name, registry) in [("good", &good.base), ("down", &down.base)] {
                let output = tokio::process::Command::new(std::env::current_exe().unwrap())
                    .args(["--exact", TEST, "--nocapture"])
                    .env("CRANIBOX_MESH_CHECK_TEST_ROOT", root.path().join(name))
                    .env("CRANIBOX_NPM_REGISTRY", registry)
                    .env(
                        "CRANIBOX_MESH_CHECK_TEST_DOWN",
                        if name == "down" { "1" } else { "0" },
                    )
                    .env_remove("CRANIBOX_RUNTIME_ROOT")
                    .env_remove("CRANIBOX_NPM_PACKAGE")
                    .kill_on_drop(true)
                    .output()
                    .await
                    .unwrap();
                assert!(
                    output.status.success(),
                    "{}\n{}",
                    String::from_utf8_lossy(&output.stdout),
                    String::from_utf8_lossy(&output.stderr)
                );
            }
            return;
        };
        let root = PathBuf::from(root);
        std::fs::create_dir_all(&root).unwrap();
        let path = root.join("peers.json");
        Config::update(&path, |_| Ok(())).unwrap();
        let identity = Config::identity(&path).unwrap();
        let public = identity.public().clone();
        let owner = OwnerKey::load_or_create(&root.join("fixture-owner")).unwrap();
        let roster_path = root.join("models/roster.json");
        std::fs::create_dir_all(roster_path.parent().unwrap()).unwrap();
        RosterStore::pin(&roster_path, &owner.public()).unwrap();
        RosterStore::load(roster_path)
            .unwrap()
            .issue(
                &owner,
                vec![RosterMember {
                    node_id: public.node_id.clone(),
                    signing_key: public.signing_key.clone(),
                    x25519_pub: public.noise_key.clone(),
                    role: Role::Node,
                    priority: 0,
                    is_claude_node: false,
                    name: "Update fixture".into(),
                    added_at: 0,
                    identity: None,
                }],
            )
            .unwrap();
        let mut pinned = Pinned::new(public.clone());
        pinned.verified = true;
        let mut grant = Grant::issue("fixture-only", Permissions::default());
        grant.peer = Some(pinned);
        let running = start_node(
            path.clone(),
            Engine::new(root.join("home")),
            Arc::new(Semaphore::new(1)),
            CancellationToken::new(),
        )
        .await
        .unwrap();
        let app = running.app.clone();
        let caller = Caller {
            node: public.node_id.clone(),
            grant,
        };
        let router = Router::new()
            .route("/api/v1/nodes/{node}/update", get(read))
            .layer(Extension(caller))
            .layer(Extension(Encrypted))
            .with_state(app);
        for check in [0, 1] {
            let response = router
                .clone()
                .oneshot(
                    axum::http::Request::get(format!(
                        "/api/v1/nodes/{}/update?check={check}",
                        public.node_id
                    ))
                    .body(Body::empty())
                    .unwrap(),
                )
                .await
                .unwrap();
            assert_eq!(response.status(), StatusCode::OK);
            let value: Value = serde_json::from_slice(
                &axum::body::to_bytes(response.into_body(), 65536)
                    .await
                    .unwrap(),
            )
            .unwrap();
            assert_eq!(value["node"], public.node_id);
            assert!(value["runtime"].is_object());
            if check == 0 {
                assert!(value["available"].is_null());
            } else if std::env::var("CRANIBOX_MESH_CHECK_TEST_DOWN").as_deref() == Ok("1") {
                assert!(value["available"].is_null());
                assert!(value["available_error"].is_string());
            } else {
                assert_eq!(value["available"]["dev"], "1.2.3");
                assert!(value["available_error"].is_null());
            }
        }
        running.shutdown().await.unwrap();
    }
}
