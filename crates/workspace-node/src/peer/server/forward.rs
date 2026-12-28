//! One authenticated control stream and one encrypted stream per TCP connection.
use super::*;
use crate::peer::secure_ws::{MARGIN, StreamSecret};
use agent_workspace_runtime::peers::desktop::MAX_CHUNK;
use tokio::{
    io::{AsyncReadExt, AsyncWriteExt},
    net::TcpStream,
    time::timeout,
};

pub(super) async fn upgrade(
    State(app): State<App>,
    Extension(caller): Extension<Caller>,
    Path((node, port, _id, action)): Path<(String, u16, uuid::Uuid, String)>,
    secret: Option<Extension<StreamSecret>>,
    ws: WebSocketUpgrade,
    Extension(key): Extension<access::AccessKey>,
) -> Result<Response, Failure> {
    check_target(&app, &node)?;
    let Some(Extension(secret)) = secret else {
        return Err(failure(StatusCode::FORBIDDEN, "encrypted pairing required"));
    };
    if port == 0 || !matches!(action.as_str(), "hold" | "ws") {
        return Err(failure(
            StatusCode::BAD_REQUEST,
            "invalid forwarding request",
        ));
    }
    let permit = app.forwards.clone().try_acquire_owned().map_err(|_| {
        failure(
            StatusCode::TOO_MANY_REQUESTS,
            "too many forwarded connections",
        )
    })?;
    let session = access::begin(&app, &caller, crate::access::Capability::PortForward, &key)?;
    let tcp = if action == "hold" {
        None
    } else {
        let address = (std::net::Ipv4Addr::LOCALHOST, port);
        let socket = timeout(Duration::from_secs(5), TcpStream::connect(address))
            .await
            .map_err(|_| failure(StatusCode::GATEWAY_TIMEOUT, "local service timed out"))?
            .map_err(|_| failure(StatusCode::BAD_GATEWAY, "local service unavailable"))?;
        Some(socket)
    };
    Ok(ws.max_message_size(MAX_CHUNK + MARGIN).max_frame_size(MAX_CHUNK + MARGIN)
        .on_upgrade(move |socket| async move {
            let _permit = permit;
            let mut socket = SecureSocket::new(socket, Some(&secret));
            let mut check = tokio::time::interval(Duration::from_millis(500));
            let mut last = Instant::now();
            let mut tcp = tcp;
            let mut buffer = vec![0; MAX_CHUNK];
            let mut writing = true;
            let mut reading = tcp.is_some();
            while reading || writing {
                tokio::select! {
                    _ = app.connections.cancelled() => break,
                    _ = check.tick() => {
                        if last.elapsed().as_secs() > 60 || !session.valid() || !Config::read(&app.path).is_ok_and(|c| {
                            c.node_id == node && c.grants.get(&caller.node).is_some_and(|g| g.usable() && g.same_credential(&caller.grant))
                        }) { break; }
                    }
                    result = async { tcp.as_mut().unwrap().read(&mut buffer[1..]).await }, if reading => {
                        let Ok(n) = result else { break };
                        reading = n != 0;
                        buffer[0] = u8::from(reading);
                        let frame = Message::Binary(buffer[..=n].to_vec().into());
                        if !matches!(timeout(Duration::from_secs(5), socket.send(frame)).await, Ok(Ok(()))) { break; }
                    }
                    event = socket.recv() => {
                        last = Instant::now();
                        match event {
                            Some(Ok(Message::Ping(data))) => if socket.send(Message::Pong(data)).await.is_err() { break; },
                            Some(Ok(Message::Pong(_))) => (),
                            Some(Ok(Message::Binary(data))) if writing => {
                                let Some(stream) = tcp.as_mut() else { break };
                                // One byte distinguishes data from a local half-close.
                                match &data[..] {
                                    [0] => { writing = false; if stream.shutdown().await.is_err() { break; } },
                                    [1, bytes @ ..] if !bytes.is_empty() => {
                                        if !matches!(timeout(Duration::from_secs(5),stream.write_all(bytes)).await, Ok(Ok(()))) { break; }
                                    },
                                    _ => break,
                                }
                            }
                            _ => break,
                        }
                    }
                }
            }
            // Both TCP halves reached EOF. Let the peer read the last data and
            // FIN frames before dropping the transport. On Windows, closing a
            // socket with an unread ping can reset it and discard queued data.
            if !reading && !writing {
                let _ = timeout(Duration::from_secs(1), async {
                    socket.send(Message::Close(None)).await?;
                    while let Some(Ok(Message::Ping(_) | Message::Pong(_))) = socket.recv().await {}
                    Ok::<_, axum::Error>(())
                }).await;
            }
        }))
}
