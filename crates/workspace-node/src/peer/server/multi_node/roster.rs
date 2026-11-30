//! Real TCP/Noise roster propagation and iroh route recovery in isolated stores.
use super::*;
use crate::access::{Capability, Mode};
use agent_workspace_runtime::{client::Fleet, peers::config::Permissions};

#[tokio::test]
async fn a_new_member_propagates_without_model_access_or_pairing_every_pair() {
    let root = tempfile::tempdir().unwrap();
    let stop = CancellationToken::new();
    let paths: Vec<_> = (0..3)
        .map(|n| root.path().join(format!("{n}/peers.json")))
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
    let relay = cranibox_net::relay::Relay::new(cranibox_net::Allowlist::new(
        identities
            .iter()
            .map(|id| cranibox_net::addr::parse_id(&id.public().signing_key).unwrap()),
    ));
    let relay_listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
    let relay_url = format!("http://{}", relay_listener.local_addr().unwrap());
    let relay_task = tokio::spawn(relay.clone().serve(
        relay_listener,
        Router::new(),
        stop.clone().cancelled_owned(),
    ));
    for path in &paths {
        std::fs::write(
            path.with_file_name("networks.json"),
            serde_json::to_vec(
                &json!({"iroh":{"relays":[relay_url],"n0_fallback":false,"lan":false}}),
            )
            .unwrap(),
        )
        .unwrap();
    }
    let owner = OwnerKey::load_or_create(&root.path().join("owner.key")).unwrap();
    let members: Vec<_> = identities
        .iter()
        .enumerate()
        .map(|(n, id)| {
            let public = id.public();
            RosterMember {
                node_id: public.node_id.clone(),
                signing_key: public.signing_key.clone(),
                x25519_pub: public.noise_key.clone(),
                role: Role::Node,
                priority: 0,
                is_claude_node: false,
                name: format!("Device {n}"),
                added_at: 0,
                identity: Some(serde_json::to_value(public).unwrap()),
            }
        })
        .collect();
    let mut running = Vec::new();
    let mut models = Vec::new();
    // Initially A and B know only A/B. C has just joined via B. Background ticks
    // are disabled so the test controls the old/new roster boundary exactly.
    for (n, path) in paths.iter().enumerate() {
        let dir = path.with_file_name("models");
        std::fs::create_dir_all(&dir).unwrap();
        agent_workspace_runtime::config::write_private(
            &dir.join("encryption.key"),
            identities[n].noise_private(),
            false,
        )
        .unwrap();
        let roster_path = dir.join("roster.json");
        RosterStore::pin(&roster_path, &owner.public()).unwrap();
        RosterStore::load(roster_path)
            .unwrap()
            .issue(&owner, members[..2].to_vec())
            .unwrap();
        // C's local roster must already include C to start its model service.
        if n == 2 {
            RosterStore::load(dir.join("roster.json"))
                .unwrap()
                .issue(&owner, members.clone())
                .unwrap();
        }
        let node = start_with_catalog(
            path.clone(),
            Engine::new(path.with_file_name("home")),
            Arc::new(Semaphore::new(1)),
            stop.clone(),
            agent_workspace_runtime::projects::Store::new(path.with_file_name("projects.json")),
        )
        .await
        .unwrap();
        let model_stop = CancellationToken::new();
        model_stop.cancel();
        let service = crate::models::Models::start_on(
            path.clone(),
            model_stop,
            Some(vec!["127.0.0.1:0".parse().unwrap()]),
        )
        .await
        .unwrap();
        assert!(node.app.models.set(service.clone()).is_ok());
        running.push(node);
        models.push(service);
    }
    // B's latest owner-signed directory introduces C to A.
    models[1].roster.issue(&owner, members.clone()).unwrap();
    // Only adjacent pairs have routes at the start: A-B and B-C.
    for (i, path) in paths.iter().enumerate() {
        Config::update(path, |config| {
            for j in 0..3 {
                if i.abs_diff(j) != 1 {
                    continue;
                }
                let public = identities[j].public().clone();
                let mut pin = Pinned::new(public.clone());
                pin.verified = true;
                let mut grant = Grant::issue(
                    &format!("{j:032x}{i:032x}"),
                    Permissions {
                        messages: true,
                        ..Default::default()
                    },
                );
                grant.peer = Some(pin.clone());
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
                        url: format!("http://{}", running[j].listener.as_ref().unwrap().address),
                        token_file,
                        allow_insecure: false,
                        local_forward_lock: None,
                        alternatives: vec![],
                        target_identity: Some(pin),
                        config_path: None,
                    },
                );
            }
            Ok(())
        })
        .unwrap();
        for other in &members {
            if other.node_id != identities[i].public().node_id {
                crate::access::Store::new(path)
                    .change(
                        &other.node_id,
                        Capability::ALL
                            .into_iter()
                            .map(|cap| (cap, Mode::Off))
                            .collect(),
                    )
                    .unwrap();
            }
        }
    }
    let mut transports = Vec::new();
    for (path, node) in paths.iter().zip(&running) {
        let transport = crate::peer::transport_iroh::Service::start(
            path.clone(),
            node.network_endpoint(),
            node.mesh_router(),
            stop.clone(),
        )
        .await;
        assert!(transport.handle().is_some());
        transports.push(transport);
    }
    assert!(!models[0].roster.is_owner_node(&members[2].node_id));
    assert!(!models[0].router.probe(&members[1].node_id).await);
    models[0].tick().await.unwrap();
    assert!(
        models[0].roster.is_owner_node(&members[2].node_id),
        "A must learn C even though B denies model access"
    );
    models[2].tick().await.unwrap();
    // Neither A nor C was explicitly paired with the other. Both directions are
    // reconstructed from the owner-signed membership and pairwise derived keys.
    for (a, c) in [(0, 2), (2, 0)] {
        let config = Config::read(&paths[a]).unwrap();
        assert!(config.routes.contains_key(&members[c].node_id));
        assert!(config.grants.contains_key(&members[c].node_id));
        assert!(
            config.routes[&members[c].node_id]
                .target_identity
                .as_ref()
                .unwrap()
                .verified
        );
        let view = crate::access::Store::new(&paths[a]).view().unwrap();
        let peer = view
            .peers
            .iter()
            .find(|p| p.node == members[c].node_id)
            .unwrap();
        assert_eq!(
            peer.capabilities[&Capability::Exec],
            Mode::Off,
            "topology must not change command policy"
        );
        assert!(view.pending.is_empty());
    }
    // Exercise the recovered A-C transport itself, not just the saved route.
    for (a, c) in [(0, 2), (2, 0)] {
        let mut last_error = String::new();
        let recovered = tokio::time::timeout(Duration::from_secs(25), async {
            loop {
                let fleet = Fleet::new(paths[a].clone());
                match fleet.get(&members[c].node_id, "/api/v1/nodes").await {
                    Ok(_) => break,
                    Err(error) => last_error = format!("{error:#}"),
                }
                tokio::time::sleep(Duration::from_millis(250)).await;
            }
        })
        .await;
        assert!(
            recovered.is_ok(),
            "peer transport {a}->{c} did not recover: {last_error}"
        );
        let denied = Fleet::new(paths[a].clone())
            .post(
                &members[c].node_id,
                &format!("/api/v1/nodes/{}/exec", members[c].node_id),
                json!({}),
            )
            .await
            .unwrap_err();
        assert!(denied.to_string().contains("capability_off"), "{denied:#}");
    }
    stop.cancel();
    for transport in transports {
        transport.shutdown().await;
    }
    for node in running {
        node.shutdown().await.unwrap();
    }
    relay.shutdown().await;
    relay_task.await.unwrap().unwrap();
}
