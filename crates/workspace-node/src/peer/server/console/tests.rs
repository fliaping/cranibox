use super::*;
use agent_workspace_runtime::client::{Api, ApiOptions};
use cranibox_net::forward::Forward;
use tower::ServiceExt;

#[test]
fn console_has_no_local_management_or_file_routes() {
    assert!(allowed_route("POST", "/api/offer"));
    assert!(allowed_route("GET", "/api/sessions/a-b/stats"));
    for path in [
        "/api/direct",
        "/api/settings",
        "/api/clipboard",
        "/api/files/download",
        "/api/wake",
        "/api/files/upload",
        "/api/sessions/../stats",
        "/api/displays",
        "/api/sessions/a/audio",
        "/api/offer/extra",
    ] {
        for method in ["GET", "POST", "DELETE"] {
            assert!(!allowed_route(method, path));
        }
    }
}

#[tokio::test(flavor = "multi_thread", worker_threads = 3)]
async fn only_pinned_encrypted_viewer_can_load_console() -> Result<()> {
    let root = tempfile::tempdir()?;
    let path = root.path().join("console/peers.json");
    let peer = root.path().join("viewer/peers.json");
    let stranger = root.path().join("other/peers.json");
    for file in [&path, &peer, &stranger] {
        std::fs::create_dir_all(file.parent().unwrap())?;
        Config::update(file, |_| Ok(()))?;
    }
    let inviter = Enrolment {
        path: path.clone(),
        identity: Config::identity(&path)?.public().clone(),
    };
    let target_id = &inviter.identity.node_id;
    assert!(controller(&Config::read(&path)?).is_err());
    let options = Options {
        n0_fallback: true,
        no_address_lookup: true,
        ..Default::default()
    };
    let mut endpoints = vec![];
    for p in [&path, &peer, &stranger] {
        endpoints
            .push(IrohNode::bind(&Config::identity(p)?.signing_seed(), options.clone()).await?);
    }
    let viewer = &endpoints[1];
    let other = &endpoints[2];
    let viewer_id = Config::identity(&peer)?.public().clone();
    let public = json!(viewer_id);
    assert!(inviter.verify(&public, &other.id()).is_err());
    inviter.verify(&public, &viewer.id())?;
    let token_file = peer.with_file_name("route.token");
    let secret = "bd".repeat(32);
    config::write_private(&token_file, secret.as_bytes(), false)?;
    let outcome = PairOutcome {
        side: Side::Inviter,
        purpose: PairPurpose::Guest,
        peer_identity: public,
        peer_node_id: viewer_id.node_id.clone(),
        peer_addr: viewer.addr(),
        issued: Some(secret),
        received: None,
        identity: None,
    };
    inviter.apply(outcome.clone()).await?;
    assert!(inviter.apply(outcome).await.is_err());
    let grant = Config::read(&path)?;
    assert_eq!(controller(&grant)?, viewer.id());
    let permissions = &grant.grants[&viewer_id.node_id].permissions;
    assert!(
        permissions.desktop
            && !permissions.exec
            && !permissions.terminals
            && !permissions.browser
            && !permissions.computer
            && !permissions.projects
    );
    let stop = CancellationToken::new();
    let running = start_role(
        path.clone(),
        None,
        Arc::new(Semaphore::new(0)),
        stop.clone(),
    )
    .await?;
    let router = running.mesh_router();
    for suffix in [
        "exec",
        "files/read",
        "update",
        "terminal/sessions",
        "computer",
        "browser",
        "exchange",
    ] {
        let request =
            Request::post(format!("/api/v1/mesh/nodes/{target_id}/{suffix}")).body(Body::empty())?;
        assert_eq!(
            router.clone().oneshot(request).await?.status(),
            StatusCode::NOT_FOUND
        );
    }
    let node = endpoints[0].clone();
    let port = node
        .endpoint()
        .bound_sockets()
        .into_iter()
        .find(|a| a.is_ipv4())
        .context("No IPv4 socket")?
        .port();
    let addr = iroh::EndpointAddr::new(node.id()).with_ip_addr(([127, 0, 0, 1], port).into());
    let allow = Allowlist::new([viewer.id()]);
    let cancel = stop.clone();
    let serve = tokio::spawn(async move {
        accept(&node, allow, router, cancel).await;
    });
    let forward = Forward::bind(viewer.clone(), 0, addr.clone()).await?;
    let denied = Forward::bind(other.clone(), 0, addr).await?;
    let api = |t: &Forward| {
        Api::direct(
            ApiOptions {
                url: format!("http://{}", t.address),
                token_file: token_file.clone(),
                allow_insecure: false,
            },
            target_id.clone(),
        )
        .unwrap()
        .with_identity(peer.clone(), Some(Pinned::new(inviter.identity.clone())))
    };
    let client = api(&forward);
    let status = client.get("/api/v1/nodes").await?;
    assert_eq!(status["nodes"][0]["desktop"], true);
    let stream = client.desktop_page(target_id).await?;
    assert_eq!(stream.page_protocol, Some(DesktopProtocol::Tailremote));
    let (mut sender, connection) =
        hyper::client::conn::http1::handshake(hyper_util::rt::TokioIo::new(stream.into_io()))
            .await?;
    tokio::spawn(connection);
    for (path, status) in [
        ("/", 200),
        ("/app.js", 200),
        ("/api/settings", 404),
        ("/api/files/download", 404),
        ("/../peers.json", 404),
    ] {
        let request = Request::get(path)
            .header("host", "localhost")
            .body(Body::empty())?;
        let res = sender.send_request(request).await?;
        assert_eq!(res.status(), status);
        let _ = axum::body::to_bytes(Body::new(res.into_body()), 524288).await?;
    }
    assert!(client.desktop_udp(target_id, 9).await.is_err());
    assert!(api(&denied).desktop_page(target_id).await.is_err());
    let no_proof = reqwest::Client::new()
        .get(format!("http://{}/api/v1/mesh/nodes", forward.address))
        .header("x-cranibox-target", target_id)
        .send()
        .await?;
    assert_eq!(no_proof.status(), StatusCode::UNAUTHORIZED);
    *running.app.sessions.lock().unwrap() = Default::default();
    drop(client.desktop_page(target_id).await?);
    Config::update(&path, |c| {
        c.grants.clear();
        Ok(())
    })?;
    assert!(client.desktop_page(target_id).await.is_err());
    tokio::time::timeout(Duration::from_secs(4), async {
        while !sender.is_closed() {
            tokio::time::sleep(Duration::from_millis(50)).await;
        }
    })
    .await?;
    stop.cancel();
    serve.await?;
    running.shutdown().await?;
    for node in endpoints {
        node.close().await;
    }
    Ok(())
}

// Manual integration check: uses the same LAN discovery as two installed nodes.
#[tokio::test(flavor = "multi_thread", worker_threads = 4)]
#[ignore = "requires a working local network for fresh endpoint discovery"]
async fn pair_then_reopen_with_fresh_service_process_state() -> Result<()> {
    use cranibox_contracts::app::{PairAcceptReq, PairConfirmReq};
    let tmp = tempfile::tempdir()?;
    let path = tmp.path().join("console/peers.json");
    let client = tmp.path().join("viewer/peers.json");
    for file in [&path, &client] {
        std::fs::create_dir_all(file.parent().unwrap())?;
        Config::update(file, |_| Ok(()))?;
    }
    let identity = Config::identity(&path)?.public().clone();
    let id = identity.node_id.clone();
    let host = Enrolment {
        identity,
        path: path.clone(),
    };
    let node = bind(&path).await?;
    let pairing = Pairing::new(node.clone(), id.clone(), Arc::new(host), None, None);
    let stop = CancellationToken::new();
    let running = start_node(
        client.clone(),
        Engine::new(tmp.path().join("home")),
        Arc::new(Semaphore::new(1)),
        stop.clone(),
    )
    .await?;
    let transport = crate::peer::transport_iroh::Service::start(
        client.clone(),
        running.network_endpoint(),
        running.mesh_router(),
        stop.clone(),
    )
    .await;
    let handle = transport.handle().context("network off")?;
    let _ = node.online(Duration::from_secs(5)).await;
    let invitation = pairing.invite(PairPurpose::Guest, None)?;
    let accepter = tokio::spawn({
        let pairing = pairing.clone();
        let node = node.clone();
        async move {
            let conn = node
                .endpoint()
                .accept()
                .await
                .context("no request")?
                .await?;
            pairing.handle(conn).await
        }
    });
    let join = handle
        .pair_accept(PairAcceptReq {
            link: invitation.link,
        })
        .await?;
    let invite = pairing.flows().pop().context("no flow")?;
    ensure!(invite.sas == join.sas, "SAS mismatch");
    let (local, remote) = tokio::join!(
        pairing.confirm(&invite.flow_id, true),
        handle.pair_confirm(&join.flow_id, PairConfirmReq { matches: true })
    );
    ensure!(
        local? == FlowState::Paired && remote? == FlowState::Paired,
        "unconfirmed"
    );
    accepter.await??;
    node.close().await;
    drop(pairing);
    drop(node);
    for _ in 0..2 {
        let cancel = CancellationToken::new();
        let task = tokio::spawn(serve(path.clone(), cancel.clone()));
        let until = tokio::time::Instant::now() + Duration::from_secs(45);
        loop {
            tokio::time::sleep(Duration::from_millis(700)).await;
            let api = agent_workspace_runtime::peers::Store::new(client.clone())
                .route(&id)?
                .api(&id)?;
            match api.desktop_page(&id).await {
                Ok(stream) => {
                    assert_eq!(stream.page_protocol, Some(DesktopProtocol::Tailremote));
                    break;
                }
                Err(error) if task.is_finished() || tokio::time::Instant::now() > until => {
                    return Err(error);
                }
                Err(_) => continue,
            }
        }
        cancel.cancel();
        task.await??;
    }
    transport.shutdown().await;
    running.shutdown().await
}
