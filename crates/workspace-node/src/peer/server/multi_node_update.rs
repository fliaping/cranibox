//! Remote updates over real TCP + Noise, with owner membership independent of grants.
use super::*;
use crate::update::{
    layout::{Layout, PointerState},
    npm,
    version::Version,
};
use agent_workspace_runtime::{
    client::Fleet,
    peers::{
        config::{Permissions, Pinned, Route},
        roster::{OwnerKey, RosterStore},
    },
};
use cranibox_contracts::roster::{Role, RosterMember, RosterView};
use flate2::{Compression, write::GzEncoder};
use sha2::{Digest, Sha512};
use std::{fs, path::Path as FsPath};

const TEST: &str = "peer::server::multi_node_update::owner_updates_and_rolls_back_over_noise";
const CHILD_ROOT: &str = "CRANIBOX_UPDATE_TEST_ROOT";
#[cfg(not(target_os = "macos"))]
const SCRIPT: &[u8] = b"#!/bin/sh\n# runtime 1.0.1\nexit 0\n";

/// The runtime payload. macOS refuses unsigned code (`platform::verify_runtime` runs
/// `codesign --verify`), so there a copy of a signed system binary stands in for the script.
fn payload() -> Vec<u8> {
    #[cfg(target_os = "macos")]
    return fs::read("/usr/bin/true").unwrap();
    #[cfg(not(target_os = "macos"))]
    SCRIPT.to_vec()
}

fn tarball(package: &str) -> Vec<u8> {
    let gzip = GzEncoder::new(Vec::new(), Compression::default());
    let mut archive = tar::Builder::new(gzip);
    let manifest = serde_json::to_vec(&json!({
        "name": package, "version": "1.0.1"
    }))
    .unwrap();
    // The executable's name differs by platform (`cranibox.exe` on Windows).
    let executable = format!("package/{}", npm::executable_relative_path());
    for (path, bytes, mode) in [
        (executable.as_str(), payload().as_slice(), 0o755),
        ("package/package.json", manifest.as_slice(), 0o644),
    ] {
        let mut header = tar::Header::new_gnu();
        header.set_size(bytes.len() as u64);
        header.set_mode(mode);
        header.set_cksum();
        archive.append_data(&mut header, path, bytes).unwrap();
    }
    crate::update::signing::sign_fixture(
        &mut archive,
        package,
        "1.0.1",
        &[(npm::executable_relative_path(), &payload())],
    );
    archive.into_inner().unwrap().finish().unwrap()
}

fn assert_api_error(result: Result<Value>, status: StatusCode, message: &str) {
    let error = result.unwrap_err();
    assert!(
        error.chain().any(|cause| {
            let text = cause.to_string();
            text.starts_with(&format!("API {}:", status.as_u16())) && text.contains(message)
        }),
        "expected {status} containing {message:?}, got {error:#}"
    );
}

#[tokio::test]
async fn owner_updates_and_rolls_back_over_noise() {
    if !crate::update::npm::tests::host_has_npm_package() {
        return;
    }
    if let Some(root) = std::env::var_os(CHILD_ROOT) {
        exercise_nodes(FsPath::new(&root), false).await;
        return;
    }

    // Set the registry only in a child process: edition 2024 environment mutation
    // would be unsafe while the rest of the library tests run in parallel. The
    // setting disappears with the child, including on assertion failure.
    let parent = std::env::var_os("CARGO_TARGET_DIR")
        .map(PathBuf::from)
        .unwrap_or_else(|| PathBuf::from(env!("CARGO_MANIFEST_DIR")));
    let root = tempfile::tempdir_in(parent).unwrap();
    let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
    let base = format!("http://{}", listener.local_addr().unwrap());
    let package = npm::platform_package("@fliaping/cranibox").unwrap();
    let bytes = tarball(&package);
    let integrity = format!("sha512-{}", STANDARD.encode(Sha512::digest(&bytes)));
    let metadata = serde_json::to_vec(&json!({
        "name": package,
        "dist-tags": {"dev": "1.0.1"},
        "versions": {"1.0.1": {
            "name": package, "version": "1.0.1",
            "dist": {"tarball": format!("{base}/runtime.tgz"), "integrity": integrity}
        }}
    }))
    .unwrap();
    let package_path = format!("/{}", package.replace('/', "%2F"));
    let calls = Arc::new(std::sync::atomic::AtomicUsize::new(0));
    let registry_calls = calls.clone();
    let app = Router::new().fallback(get(move |uri: axum::http::Uri| {
        let (bytes, metadata, package_path, calls) = (
            bytes.clone(),
            metadata.clone(),
            package_path.clone(),
            registry_calls.clone(),
        );
        async move {
            let body = if uri.path() == "/runtime.tgz" {
                bytes
            } else {
                assert_eq!(uri.path(), package_path);
                metadata
            };
            calls.fetch_add(1, std::sync::atomic::Ordering::SeqCst);
            body
        }
    }));
    let stop = CancellationToken::new();
    let registry_stop = stop.clone();
    let registry = tokio::spawn(async move {
        axum::serve(listener, app)
            .with_graceful_shutdown(registry_stop.cancelled_owned())
            .await
            .unwrap();
    });
    let output = tokio::time::timeout(
        Duration::from_secs(90),
        tokio::process::Command::new(std::env::current_exe().unwrap())
            .args(["--exact", TEST, "--nocapture"])
            .env(CHILD_ROOT, root.path())
            .env("CRANIBOX_NPM_REGISTRY", base)
            .env_remove("CRANIBOX_NPM_PACKAGE")
            .env_remove("CRANIBOX_RUNTIME_ROOT")
            .env_remove("CRANIBOX_RUNTIME_MANAGED")
            .env_remove("CRANIBOX_RUNTIME_VERSION")
            .kill_on_drop(true)
            .output(),
    )
    .await
    .expect("remote update fixture timed out")
    .unwrap();
    stop.cancel();
    registry.await.unwrap();
    assert!(
        output.status.success(),
        "remote update fixture failed:\n{}\n{}",
        String::from_utf8_lossy(&output.stdout),
        String::from_utf8_lossy(&output.stderr)
    );
    // Owner install fetches metadata and payload. The shared manager's approved
    // retry after rollback resolves metadata and reuses the verified payload.
    assert_eq!(calls.load(std::sync::atomic::Ordering::SeqCst), 3);
}

async fn exercise_nodes(root: &FsPath, full: bool) {
    let paths: Vec<_> = (0..3)
        .map(|n| root.join(format!("node-{n}/peers.json")))
        .collect();
    let mut identities = Vec::new();
    for path in &paths {
        fs::create_dir_all(path.parent().unwrap()).unwrap();
        Config::update(path, |config| {
            config.listener = Some(Listener {
                address: "127.0.0.1:0".parse().unwrap(),
                allow_insecure: false,
            });
            Ok(())
        })
        .unwrap();
        identities.push(Config::identity(path).unwrap());
    }
    let owner = OwnerKey::load_or_create(&root.join("owner.key")).unwrap();
    let members: Vec<_> = identities[..2]
        .iter()
        .enumerate()
        .map(|(n, identity)| {
            let public = identity.public();
            RosterMember {
                node_id: public.node_id.clone(),
                signing_key: public.signing_key.clone(),
                x25519_pub: public.noise_key.clone(),
                role: if n == 0 { Role::Hub } else { Role::Node },
                priority: n as u8,
                is_claude_node: false,
                name: format!("Device {n}"),
                added_at: 0,
                identity: None,
            }
        })
        .collect();
    for path in &paths[..2] {
        let roster_path = path.with_file_name("models").join("roster.json");
        fs::create_dir_all(roster_path.parent().unwrap()).unwrap();
        RosterStore::pin(&roster_path, &owner.public()).unwrap();
        let roster = RosterStore::load(roster_path).unwrap();
        roster.issue(&owner, members.clone()).unwrap();
        assert!(!roster.is_owner_node(&identities[2].public().node_id));
    }
    assert!(
        !paths[2]
            .with_file_name("models")
            .join("roster.json")
            .exists()
    );

    let layout = Layout::new(paths[1].with_file_name("runtime"));
    let old = Version::parse("1.0.0").unwrap();
    let stage = layout.begin_stage(&old).unwrap();
    fs::create_dir(stage.join("bin")).unwrap();
    let exe = stage.join(npm::executable_relative_path());
    fs::write(&exe, payload()).unwrap();
    crate::update::platform::verify_runtime(&exe).unwrap();
    layout.commit_stage(&old).unwrap();
    layout.activate(&old).unwrap();
    layout.confirm(&old).unwrap();

    let stop = CancellationToken::new();
    let mut running = Vec::new();
    let mut addresses = Vec::new();
    for path in &paths {
        let node = start_node(
            path.clone(),
            Engine::new(path.with_file_name("home")),
            Arc::new(Semaphore::new(1)),
            stop.clone(),
        )
        .await
        .unwrap();
        addresses.push(node.listener.as_ref().unwrap().address);
        running.push(node);
    }
    for (i, path) in paths.iter().enumerate() {
        Config::update(path, |config| {
            for (j, identity) in identities.iter().enumerate() {
                if i == j {
                    continue;
                }
                let public = identity.public().clone();
                let mut pinned = Pinned::new(public.clone());
                pinned.verified = true;
                let mut grant = Grant::issue(
                    &format!("{j:032x}{i:032x}"),
                    Permissions {
                        exec: true,
                        terminals: true,
                        ..Default::default()
                    },
                );
                grant.peer = Some(pinned.clone());
                config.grants.insert(public.node_id.clone(), grant);
                let token_file = path.with_file_name(format!("route-{j}.token"));
                agent_workspace_runtime::config::write_private(
                    &token_file,
                    format!("{i:032x}{j:032x}").as_bytes(),
                    false,
                )?;
                config.routes.insert(
                    public.node_id,
                    Route {
                        url: format!("http://{}", addresses[j]),
                        token_file,
                        allow_insecure: false,
                        local_forward_lock: None,
                        alternatives: vec![],
                        target_identity: Some(pinned),
                        config_path: None,
                    },
                );
            }
            Ok(())
        })
        .unwrap();
        for identity in &identities {
            if identity.public().node_id != Config::read(path).unwrap().node_id {
                use crate::access::Capability::*;
                crate::access::allow_fixture(
                    path,
                    &identity.public().node_id,
                    &[Update, Exec, Terminals],
                );
            }
        }
    }

    let a = Fleet::new(paths[0].clone());
    let c = Fleet::new(paths[2].clone());
    let b = &identities[1].public().node_id;
    let path = format!("/api/v1/nodes/{b}/update");
    let info = a.get(b, &path).await.unwrap();
    assert_eq!(info["node"], *b);
    assert_eq!(info["runtime"]["managed"], true);
    assert_eq!(info["runtime"]["can_update"], true);
    assert_eq!(info["runtime"]["state"], "confirmed");
    assert_eq!(info["runtime"]["version"], "1.0.0");

    assert_eq!(info["remote_full"], full);
    assert_eq!(info["update_source"], "auto");
    let selected = a
        .get(b, &format!("{path}?check=0&source=github"))
        .await
        .unwrap();
    assert_eq!(selected["update_source"], "github");
    assert!(selected["available"].is_null());
    if !full {
        assert_api_error(
            a.post(b, &path, json!({"spec": "1.0.1", "full": true}))
                .await,
            StatusCode::CONFLICT,
            "Desktop launcher required",
        );
    }
    assert_api_error(
        c.post(b, &path, json!({"spec": "1.0.1", "full": true}))
            .await,
        StatusCode::FORBIDDEN,
        "owner roster membership required",
    );
    let mut body = if full {
        json!({"spec":"1.0.1", "full":true})
    } else {
        json!({"spec":"dev"})
    };
    let exports = paths[0].with_file_name("runtime");
    if exports.join("exports").exists() {
        use crate::update::direct;
        let offer = direct::offer(&exports, &info).unwrap();
        assert_eq!(offer["version"], "1.0.1");
        assert_eq!(offer["full"], true);
        direct::attach(&exports, &info, &mut body).unwrap();
        let sender = &identities[0].public().node_id;
        let platform = direct::platform().unwrap();
        let url = format!("/api/v1/nodes/{sender}/update/packages/{platform}/1.0.1/runtime/0");
        assert_api_error(
            c.get(sender, &url).await,
            StatusCode::FORBIDDEN,
            "owner roster membership required",
        );
        let mut invalid = body.clone();
        invalid["spec"] = json!("1.0.2");
        assert_api_error(
            a.post(b, &path, invalid).await,
            StatusCode::BAD_REQUEST,
            "does not match",
        );
        let dir = exports.join("exports").join(platform).join("1.0.1");
        let file = dir.join("desktop.tgz");
        let original = fs::read(&file).unwrap();
        fs::write(&file, vec![0; original.len()]).unwrap();
        let rejected = a.post(b, &path, body.clone()).await.unwrap();
        let progress = format!("{path}/{}", rejected["id"].as_str().unwrap());
        tokio::time::timeout(Duration::from_secs(15), async {
            loop {
                let failed = a.get(b, &progress).await.unwrap();
                if failed["phase"] == "failed" {
                    assert!(
                        failed["error"]
                            .as_str()
                            .unwrap()
                            .contains("SHA-512 mismatch"),
                        "{failed}"
                    );
                    break;
                }
                tokio::time::sleep(Duration::from_millis(40)).await;
            }
        })
        .await
        .unwrap();
        assert_eq!(layout.pointer().unwrap().unwrap().current, "1.0.0");
        assert!(!root.join("install-requested").exists());
        fs::write(file, original).unwrap();

        // A viewer starts after the initial check, while the signed release is
        // being transferred. The same version must be retryable once idle.
        use agent_workspace_runtime::peers::config::{Desktop, DesktopProtocol};
        use std::sync::atomic::{AtomicBool, Ordering};
        let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
        Config::update(&paths[1], |config| {
            config.desktop = Some(Desktop {
                address: listener.local_addr()?,
                protocol: DesktopProtocol::Tailremote,
            });
            Ok(())
        })
        .unwrap();
        let busy = Arc::new(AtomicBool::new(false));
        let status = Router::new().route(
            "/api/status",
            get(move || {
                let connections = u32::from(busy.swap(true, Ordering::SeqCst));
                async move { axum::Json(json!({"connections":connections})) }
            }),
        );
        let server = tokio::spawn(async move { axum::serve(listener, status).await.unwrap() });
        let paused = a.post(b, &path, body.clone()).await.unwrap();
        let progress = format!("{path}/{}", paused["id"].as_str().unwrap());
        tokio::time::timeout(Duration::from_secs(15), async {
            loop {
                let state = a.get(b, &progress).await.unwrap();
                assert_ne!(state["phase"], "activated");
                if state["phase"] == "failed" {
                    assert!(
                        state["error"]
                            .as_str()
                            .unwrap()
                            .contains("Active remote sessions"),
                        "{state}"
                    );
                    break;
                }
                tokio::time::sleep(Duration::from_millis(40)).await;
            }
        })
        .await
        .unwrap();
        assert_eq!(layout.pointer().unwrap().unwrap().current, "1.0.0");
        assert!(
            !layout
                .version_dir(&Version::parse("1.0.1").unwrap())
                .exists()
        );
        assert!(!root.join("install-requested").exists());
        Config::update(&paths[1], |config| {
            config.desktop = None;
            Ok(())
        })
        .unwrap();
        server.abort();
    }
    let started = a.post(b, &path, body).await.unwrap();
    let id = started["id"].as_str().unwrap();
    uuid::Uuid::parse_str(id).unwrap();
    let progress_path = format!("{path}/{id}");
    let activated = tokio::time::timeout(Duration::from_secs(30), async {
        loop {
            match a.get(b, &progress_path).await {
                Ok(status) => {
                    assert_ne!(status["phase"], "failed", "{status}");
                    if status["phase"] == "activated"
                        && layout.pointer().unwrap().unwrap().state == PointerState::Pending
                    {
                        break status;
                    }
                }
                // The accepted task may not have persisted its initial status yet.
                Err(error) => {
                    assert_api_error(Err(error), StatusCode::NOT_FOUND, "unknown update id")
                }
            }
            tokio::time::sleep(Duration::from_millis(20)).await;
        }
    })
    .await
    .expect("update did not activate within 30 seconds");
    assert_eq!(activated["from"], "1.0.0");
    assert_eq!(activated["to"], "1.0.1");
    let pending = layout.pointer().unwrap().unwrap();
    assert_eq!(pending.current, "1.0.1");
    assert_eq!(pending.previous.as_deref(), Some("1.0.0"));
    assert_eq!(pending.state, PointerState::Pending);
    let installed = layout.version_dir(&Version::parse("1.0.1").unwrap());
    assert!(installed.is_dir());
    let exe = installed.join(npm::executable_relative_path());
    assert_eq!(fs::read(&exe).unwrap(), payload());
    #[cfg(unix)]
    {
        use std::os::unix::fs::PermissionsExt;
        assert_eq!(
            fs::metadata(&exe).unwrap().permissions().mode() & 0o777,
            0o755
        );
    }

    assert_api_error(
        c.get(b, &path).await,
        StatusCode::FORBIDDEN,
        "owner roster membership required",
    );
    assert_api_error(
        c.post(b, &path, json!({"spec": "dev"})).await,
        StatusCode::FORBIDDEN,
        "owner roster membership required",
    );
    assert_api_error(
        c.get(b, &progress_path).await,
        StatusCode::FORBIDDEN,
        "owner roster membership required",
    );
    let rollback_path = format!("{path}/rollback");
    assert_api_error(
        c.post(b, &rollback_path, json!({})).await,
        StatusCode::FORBIDDEN,
        "owner roster membership required",
    );
    assert_api_error(
        a.post(b, &path, json!({"spec": "../x"})).await,
        StatusCode::BAD_REQUEST,
        "spec must be a version or a dist-tag",
    );
    let wrong_path = format!("/api/v1/nodes/{}/update", identities[0].public().node_id);
    assert_api_error(
        a.post(b, &wrong_path, json!({"spec": "dev"})).await,
        StatusCode::NOT_FOUND,
        "target is not this node",
    );
    assert_api_error(
        a.post(b, &path, json!({"spec": "dev"})).await,
        StatusCode::CONFLICT,
        "an update is already in progress",
    );
    assert_eq!(layout.pointer().unwrap().unwrap(), pending);
    assert_eq!(a.get(b, &progress_path).await.unwrap(), activated);

    if full {
        assert_eq!(activated["full"], true);
        // Activation is visible before the shell has acknowledged install_app.
        tokio::time::timeout(Duration::from_secs(10), async {
            let lock = fs::OpenOptions::new()
                .read(true)
                .write(true)
                .open(paths[1].with_file_name("runtime").join("update.lock"))
                .unwrap();
            while !root.join("install-requested").is_file()
                || fs2::FileExt::try_lock_exclusive(&lock).is_err()
            {
                tokio::time::sleep(Duration::from_millis(20)).await;
            }
        })
        .await
        .expect("target shell did not finish handling the request");
        assert!(a.get(b, &progress_path).await.unwrap()["warning"].is_null());
    }
    let rolled_back = a.post(b, &rollback_path, json!({})).await.unwrap();
    assert_ne!(rolled_back["full"], true);
    assert_eq!(rolled_back["phase"], "rolled_back");
    assert_eq!(rolled_back["id"], id);
    assert_eq!(rolled_back["from"], "1.0.1");
    assert_eq!(rolled_back["to"], "1.0.0");
    let pointer = layout.pointer().unwrap().unwrap();
    assert_eq!(pointer.current, "1.0.0");
    assert_eq!(pointer.state, PointerState::Confirmed);
    assert!(
        pointer.failed.is_empty(),
        "an owner's rollback keeps 1.0.1 installable"
    );
    assert_eq!(rolled_back["spec"], "rollback");
    assert!(rolled_back["error"].is_null());
    assert_eq!(a.get(b, &progress_path).await.unwrap(), rolled_back);
    if !full {
        shared_manager_updates(
            &paths[1],
            &c,
            &identities[2].public().node_id,
            b,
            &progress_path,
        )
        .await;
    }
    for node in running {
        node.shutdown().await.unwrap();
    }
}

async fn shared_manager_updates(
    peers: &FsPath,
    guest: &Fleet,
    node: &str,
    host: &str,
    other_job: &str,
) {
    use crate::access::{
        ApprovalDecision, Capability::Update, DecideRequest, DurationScope, Mode, Store,
    };
    use cranibox_contracts::app::Relation;
    let path = format!("/api/v1/nodes/{host}/update");
    let store = Store::new(peers);
    Config::update(peers, |config| {
        config.routes.remove(node);
        config.grants.get_mut(node).unwrap().permissions = Permissions {
            desktop: true,
            ..Default::default()
        };
        Ok(())
    })
    .unwrap();
    crate::app::known::update(peers, node, |k| k.relation = Some(Relation::Guest)).unwrap();
    // A legacy Allow setting with no explicit delegation and a desktop-only pairing
    // must both fail. Saving another switch must not opt an old policy in.
    assert_api_error(
        guest.get(host, &path).await,
        StatusCode::FORBIDDEN,
        "owner roster",
    );
    store.change(node, [(Update, Mode::Off)].into()).unwrap();
    let offers = guest.get(host, "/api/v1/nodes").await.unwrap();
    assert_eq!(offers["nodes"][0]["update"], false);
    assert_api_error(
        guest.get(host, &path).await,
        StatusCode::FORBIDDEN,
        "owner roster",
    );
    store.change(node, [(Update, Mode::Ask)].into()).unwrap();
    let offers = guest.get(host, "/api/v1/nodes").await.unwrap();
    assert_eq!(offers["nodes"][0]["update"], true);
    let info = guest.get(host, &path).await.unwrap();
    assert_eq!(info["delegated"], true);
    assert!(info["direct_key"].is_null() && info["status"].is_null());
    let denied = [
        guest.get(host, other_job).await,
        guest
            .get(
                host,
                &format!("{path}/packages/linux-x64-gnu/1.0.1/runtime/0"),
            )
            .await,
        guest
            .post(host, &format!("{path}/rollback"), json!({}))
            .await,
        guest
            .post(host, &path, json!({"spec":"1.0.1", "force":true}))
            .await,
        guest
            .post(host, &path, json!({"spec":"1.0.1", "release":{}}))
            .await,
    ];
    for result in denied {
        assert_api_error(result, StatusCode::FORBIDDEN, "owner roster");
    }
    let body = json!({"spec":"1.0.1"});
    let request = || async {
        let error = guest.post(host, &path, body.clone()).await.unwrap_err();
        let (_, pending) = agent_workspace_runtime::client::access_refusal(&error).unwrap();
        assert_eq!(pending["error"], "approval_required");
        pending["request_id"].as_str().unwrap().to_owned()
    };
    let old = request().await;
    store.change(node, [(Update, Mode::Allow)].into()).unwrap();
    let id = request().await;
    assert_ne!(id, old);
    store
        .decide(
            &id,
            DecideRequest {
                decision: ApprovalDecision::Approve,
                scope: Some(DurationScope::Hours8),
            },
        )
        .unwrap();
    let started = guest.post(host, &path, body.clone()).await.unwrap();
    let progress = format!("{path}/{}", started["id"].as_str().unwrap());
    tokio::time::timeout(Duration::from_secs(10), async {
        loop {
            let status = guest.get(host, &progress).await.unwrap();
            assert_ne!(status["phase"], "failed", "{status}");
            if status["phase"] == "activated" {
                break;
            }
            tokio::time::sleep(Duration::from_millis(20)).await;
        }
    })
    .await
    .unwrap();
    store.initialize().unwrap();
    assert_eq!(guest.get(host, &progress).await.unwrap()["to"], "1.0.1");
    assert_eq!(
        guest.get(host, &path).await.unwrap()["status"]["id"],
        started["id"]
    );
    store.change(node, [(Update, Mode::Off)].into()).unwrap();
    assert_api_error(
        guest.get(host, &progress).await,
        StatusCode::FORBIDDEN,
        "owner roster",
    );
    store.change(node, [(Update, Mode::Ask)].into()).unwrap();
    Config::update(peers, |config| {
        let grant = config.grants.get_mut(node).unwrap();
        let mut new = Grant::issue("renewed-pairing", grant.permissions.clone());
        new.peer = grant.peer.clone();
        *grant = new;
        Ok(())
    })
    .unwrap();
    assert!(!store.is_enabled(node, Update));
}

/// A local registry, a real signed fixture bundle and a recording shell. Do not
/// install anything or restart the machine running the test.
#[cfg(target_os = "macos")]
#[tokio::test]
async fn remote_full_stages_both_packages_and_calls_only_the_target_shell() {
    const TEST_FULL: &str = concat!(
        module_path!(),
        "::remote_full_stages_both_packages_and_calls_only_the_target_shell"
    );
    if let Some(root) = std::env::var_os(CHILD_ROOT) {
        exercise_nodes(FsPath::new(&root), true).await;
        return;
    }
    full_fixture(TEST_FULL, false).await;
    if crate::update::direct::platform().is_some() {
        full_fixture(TEST_FULL, true).await;
    }
}

#[cfg(target_os = "macos")]
async fn full_fixture(test: &str, direct: bool) {
    let root = tempfile::tempdir().unwrap();
    let bundle = root.path().join("app").join("Cranibox.app");
    let exe = bundle.join("Contents/MacOS/cranibox");
    fs::create_dir_all(exe.parent().unwrap()).unwrap();
    fs::copy("/usr/bin/true", &exe).unwrap();
    fs::write(
        bundle.join("Contents/Info.plist"),
        r#"<plist version="1.0"><dict>
        <key>CFBundleIdentifier</key><string>com.cranibox.node</string>
        <key>CFBundleExecutable</key><string>cranibox</string>
        <key>CFBundlePackageType</key><string>APPL</string>
    </dict></plist>"#,
    )
    .unwrap();
    assert!(
        std::process::Command::new("/usr/bin/codesign")
            .args(["-f", "-s", "-"])
            .arg(&bundle)
            .status()
            .unwrap()
            .success()
    );
    if direct {
        use rand::RngCore;
        let mut bytes = vec![0; 600 * 1024];
        rand::rng().fill_bytes(&mut bytes);
        fs::create_dir_all(bundle.join("Contents/Resources")).unwrap();
        fs::write(bundle.join("Contents/Resources/sample"), bytes).unwrap();
        assert!(
            std::process::Command::new("/usr/bin/codesign")
                .args(["-f", "-s", "-"])
                .arg(&bundle)
                .status()
                .unwrap()
                .success()
        );
    }
    let mut archive = tar::Builder::new(GzEncoder::new(Vec::new(), Compression::default()));
    archive
        .append_dir_all("package/app/Cranibox.app", &bundle)
        .unwrap();
    let desktop_package = npm::desktop_package("@fliaping/cranibox").unwrap();
    let hashes = crate::update::signing::digests(root.path(), "app").unwrap();
    crate::update::signing::sign_hashes(&mut archive, &desktop_package, "1.0.1", hashes);
    let desktop = archive.into_inner().unwrap().finish().unwrap();
    let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
    let base = format!("http://{}", listener.local_addr().unwrap());
    let runtime = npm::platform_package("@fliaping/cranibox").unwrap();
    let mut files = std::collections::HashMap::new();
    for (package, name, bytes) in [
        (runtime.clone(), "runtime", tarball(&runtime)),
        (
            npm::desktop_package("@fliaping/cranibox").unwrap(),
            "desktop",
            desktop,
        ),
    ] {
        let integrity = format!("sha512-{}", STANDARD.encode(Sha512::digest(&bytes)));
        let metadata = json!({"name":package, "versions":{"1.0.1":{
            "name":package, "version":"1.0.1", "dist":{"tarball":format!("{base}/{name}.tgz"), "integrity":integrity}
        }}});
        files.insert(
            format!("/{}", package.replace('/', "%2F")),
            serde_json::to_vec(&metadata).unwrap(),
        );
        files.insert(format!("/{name}.tgz"), bytes);
    }
    if direct {
        crate::update::direct::test_export(
            &root.path().join("node-0/runtime"),
            &files["/runtime.tgz"],
            Some(&files["/desktop.tgz"]),
        );
    }
    let dir = root.path().to_owned();
    let record_install = move |headers: HeaderMap, Json(body): Json<Value>| async move {
        assert_eq!(headers["authorization"], "Bearer fixture-shell");
        assert_eq!(
            body,
            json!({"operation":"install_app", "body":{"version":"1.0.1"}})
        );
        let staged = dir.join("node-1/runtime/app-staging/1.0.1/app/Cranibox.app");
        assert!(staged.join("Contents/MacOS/cranibox").is_file());
        fs::write(dir.join("install-requested"), []).unwrap();
        Json(json!({}))
    };
    let app = Router::new()
        .route("/shell", post(record_install))
        .fallback(get(move |uri: axum::http::Uri| {
            let bytes = files[uri.path()].clone();
            async move { bytes }
        }));
    let server = tokio::spawn(async move { axum::serve(listener, app).await.unwrap() });
    let output = tokio::time::timeout(
        Duration::from_secs(90),
        tokio::process::Command::new(std::env::current_exe().unwrap())
            .args(["--exact", test.split_once("::").unwrap().1, "--nocapture"])
            .env(CHILD_ROOT, root.path())
            .env(
                "CRANIBOX_NPM_REGISTRY",
                if direct { "http://127.0.0.1:1" } else { &base },
            )
            .env("CRANIBOX_SHELL_URL", &base)
            .env("CRANIBOX_SHELL_TOKEN", "fixture-shell")
            .env("CRANIBOX_SHELL_EXE", exe)
            .env("CRANIBOX_SHELL_API", "1")
            .env("CRANIBOX_SHELL_VERSION", "1.0.0")
            .env("CRANIBOX_RUNTIME_MANAGED", "1")
            .env_remove("CRANIBOX_NPM_PACKAGE")
            .env_remove("CRANIBOX_RUNTIME_ROOT")
            .env_remove("CRANIBOX_RUNTIME_VERSION")
            .kill_on_drop(true)
            .output(),
    )
    .await
    .unwrap()
    .unwrap();
    server.abort();
    assert!(
        output.status.success() && root.path().join("install-requested").is_file(),
        "{} {}",
        String::from_utf8_lossy(&output.stdout),
        String::from_utf8_lossy(&output.stderr)
    );
}
