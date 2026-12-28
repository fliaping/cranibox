//! Agent-scoped TCP listeners. Both ends bind only to IPv4 loopback.
use crate::{
    client::{Api, Fleet, access_refusal},
    peers::desktop::{Event, MAX_CHUNK, Stream},
};
use anyhow::{Context, Result, ensure};
use serde::Deserialize;
use serde_json::{Value, json};
use std::{collections::HashMap, net::Ipv4Addr, sync::Arc, time::Duration};
use tokio::{
    io::{AsyncReadExt, AsyncWriteExt},
    net::{TcpListener, TcpStream},
    task::{JoinHandle, JoinSet},
};
use uuid::Uuid;

pub const NAME: &str = "workspace_port_forward";
pub fn tool() -> Value {
    json!({"name":NAME,"description":"Open a temporary TCP listener on 127.0.0.1 on this agent's device for a paired device's 127.0.0.1:remote_port. Requires Port forwarding permission. For open supply node and remote_port; omit local_port or use 0 to allocate one. Retry identical arguments after approval. List or close by id. Stops when MCP exits.",
        "inputSchema":{"type":"object","properties":{
            "action":{"type":"string","enum":["open","list","close"]},"node":{"type":"string"},
            "remote_port":{"type":"integer","minimum":1,"maximum":65535},
            "local_port":{"type":"integer","minimum":0,"maximum":65535},"id":{"type":"string"}
        },"required":["action"],"additionalProperties":false}})
}
#[derive(Deserialize)]
#[serde(tag = "action", rename_all = "snake_case", deny_unknown_fields)]
enum Action {
    Open {
        node: String,
        remote_port: u16,
        #[serde(default)]
        local_port: u16,
    },
    List {},
    Close {
        id: Uuid,
    },
}
struct Listener {
    info: Value,
    task: JoinHandle<()>,
}
impl Drop for Listener {
    fn drop(&mut self) {
        self.task.abort();
    }
}
#[derive(Default)]
pub struct Forwards {
    listeners: HashMap<Uuid, Listener>,
    pending: HashMap<(String, u16, u16), Uuid>,
}
impl Forwards {
    pub async fn call(&mut self, fleet: &Fleet, args: Value) -> Result<Value> {
        self.listeners.retain(|_, entry| !entry.task.is_finished());
        match serde_json::from_value(args)? {
            Action::List {} => Ok(
                json!({"forwards": self.listeners.values().map(|l| &l.info).collect::<Vec<_>>()}),
            ),
            Action::Close { id } => {
                if let Some(mut entry) = self.listeners.remove(&id) {
                    entry.task.abort();
                    let _ = (&mut entry.task).await;
                }
                Ok(json!({"closed": id}))
            }
            Action::Open {
                node,
                remote_port,
                local_port,
            } => {
                ensure!(remote_port > 0, "remote_port must be positive");
                if let Some(entry) = self.listeners.values().find(|entry| {
                    entry.info["node"] == node
                        && entry.info["remote_port"] == remote_port
                        && (local_port == 0 || entry.info["local_port"] == local_port)
                }) {
                    return Ok(entry.info.clone());
                }
                ensure!(self.listeners.len() < 16, "too many open forwards");
                let api = Arc::new(fleet.api(&node)?);
                let listener = TcpListener::bind((Ipv4Addr::LOCALHOST, local_port))
                    .await
                    .context("bind local TCP port")?;
                let addr = listener.local_addr()?;
                let key = (node.clone(), remote_port, local_port);
                if self.pending.len() >= 64 && !self.pending.contains_key(&key) {
                    self.pending.clear();
                }
                let id = *self.pending.entry(key.clone()).or_insert_with(Uuid::new_v4);
                let control = match api.forward_stream(&node, remote_port, id, true).await {
                    Ok(control) => control,
                    Err(error) => {
                        if let Some((_, body)) = access_refusal(&error) {
                            return Ok(body);
                        }
                        return Err(error);
                    }
                };
                self.pending.remove(&key);
                let info = json!({"id": id, "node": node, "remote_port": remote_port, "local_port": addr.port(), "address": addr.to_string()});
                let task = tokio::spawn(listen(listener, control, api, node, remote_port, id));
                self.listeners.insert(
                    id,
                    Listener {
                        info: info.clone(),
                        task,
                    },
                );
                Ok(info)
            }
        }
    }
}

async fn listen(
    listener: TcpListener,
    mut control: Stream,
    api: Arc<Api>,
    node: String,
    port: u16,
    id: Uuid,
) {
    // Dropping the listener also aborts all children, including handshakes in progress.
    let mut clients = JoinSet::new();
    loop {
        tokio::select! {
            biased;
            _ = control.output.recv() => break,
            _ = clients.join_next(), if !clients.is_empty() => (),
            accepted = listener.accept(), if clients.len() < 16 => {
                let Ok((socket, _)) = accepted else { break };
                let api = api.clone();
                let node = node.clone();
                clients.spawn(async move {
                    let stream = api.forward_stream(&node, port, id, false).await?;
                    pump(socket, stream).await
                });
            }
        }
    }
}
async fn pump(mut socket: TcpStream, mut stream: Stream) -> Result<()> {
    let mut buffer = vec![0; MAX_CHUNK];
    buffer[0] = 1;
    let mut reading = true;
    let mut writing = true;
    loop {
        tokio::select! {
            result = socket.read(&mut buffer[1..]), if reading => {
                let count = result?;
                reading = count != 0;
                let frame = if reading { buffer[..=count].to_vec() } else { vec![0] };
                tokio::time::timeout(Duration::from_secs(10),stream.send_wait(frame)).await??;
            }
            event = stream.output.recv() => match event {
                Some(Event::Data(frame)) if writing => match &frame[..] {
                    [0] => {
                        socket.shutdown().await?;
                        writing = false;
                    }
                    [1, bytes @ ..] if !bytes.is_empty() => tokio::time::timeout(Duration::from_secs(10), socket.write_all(bytes)).await??,
                    _ => anyhow::bail!("invalid TCP frame"),
                },
                _ => return Ok(()),
            }
        }
    }
}
