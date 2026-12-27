//! Opt-in target-authorized direct transport, independent of the Workspace gateway.
pub(crate) mod browser_proxy;
pub mod config;
pub(crate) mod routing;
pub(crate) mod secure_ws;
mod server;
pub mod transport_iroh;
pub(crate) use server::NetworkEndpoint;
pub(crate) use server::start_node;
pub use server::{Running, start};

use agent_workspace_pty::engine::Engine;
use agent_workspace_runtime::{
    client, config as secrets,
    protocol::{ExecRequest, MAX_PARALLEL, valid_node_id},
};
use anyhow::{Context, Result, ensure};
use clap::Subcommand;
use config::{Config, Grant, Listener, Permissions, Route};
use serde_json::json;
use std::{
    net::SocketAddr,
    path::{Path, PathBuf},
    sync::Arc,
};
use tokio_util::sync::CancellationToken;

#[derive(Debug, Subcommand)]
pub enum Command {
    /// Create or show this device's persistent direct identity, without secrets.
    Identity,
    /// Grant a caller access on THIS target; writes a new private token file.
    Grant {
        #[arg(long)]
        node: String,
        #[arg(long = "output-token")]
        token_file: PathBuf,
        #[arg(long)]
        exec: bool,
        #[arg(long)]
        terminals: bool,
        #[arg(long)]
        desktop: bool,
        /// Agent screenshot/input/window actions, with a short input lease.
        #[arg(long)]
        computer: bool,
        /// Full control of all tabs in the target's explicitly shared Chromium browser.
        #[arg(long)]
        browser: bool,
        /// Strict mode (the default): accept only end-to-end sessions from the pinned key and
        /// refuse every capability until the owner compared the pairing code (peer verify).
        #[arg(long, conflicts_with = "allow_unverified")]
        require_verified: bool,
        /// Less safe opt-out: allow the caller before its pairing code is verified, and allow
        /// plaintext bearer requests.
        #[arg(long)]
        allow_unverified: bool,
        /// Agent-to-agent content from this caller: hold (default, human approval queue),
        /// accept, or refuse.
        #[arg(long, value_enum, default_value = "hold")]
        inbound: InboundPolicy,
    },
    /// Change how agent-to-agent content from an authorized caller is handled.
    Inbound {
        #[arg(long)]
        node: String,
        #[arg(long, value_enum)]
        policy: InboundPolicy,
    },
    /// Mark a paired key as verified after comparing the pairing code shown on both devices.
    Verify {
        #[arg(long)]
        node: String,
        #[arg(long)]
        code: String,
    },
    /// Revoke a caller on THIS target; running direct commands and attachments are cancelled.
    Revoke {
        #[arg(long)]
        node: String,
    },
    /// Save an opt-in listener used by both the normal service and standalone peer serve.
    Listen {
        #[arg(long)]
        address: SocketAddr,
        #[arg(long)]
        allow_private_http: bool,
    },
    /// Disable the listener for the next service start.
    Disable,
    /// Share an existing loopback desktop server. Omit --address to stop sharing.
    Desktop {
        #[arg(long)]
        address: Option<SocketAddr>,
        #[arg(long, default_value = "tailremote", value_parser = ["tailremote", "selkies"])]
        protocol: String,
    },
    /// Share an existing local desktop bridge. Omit --address to disable Computer Use.
    Computer {
        #[arg(long)]
        address: Option<SocketAddr>,
        /// Private file with the bridge's bearer token (required on Android, where every
        /// app can reach loopback).
        #[arg(long, requires = "address")]
        token_file: Option<PathBuf>,
    },
    /// Owner-only Computer Use status, emergency stop or resume as typed JSON.
    ComputerOwner {
        #[arg(long)]
        command: String,
    },
    /// Add Computer Use to an existing grant, keeping its credential.
    Allow {
        #[arg(long)]
        node: String,
        #[arg(long)]
        computer: bool,
    },
    /// Share an existing loopback Chromium CDP browser, or the Chrome profile whose
    /// remote debugging is allowed (`--profile`). Omit both to disable.
    Browser {
        #[arg(long, conflicts_with = "profile")]
        address: Option<SocketAddr>,
        #[arg(long)]
        profile: Option<PathBuf>,
    },
    /// Owner-only browser status, emergency stop or resume as typed JSON.
    BrowserOwner {
        #[arg(long)]
        command: String,
    },
    /// Register an outbound direct route using a token issued by that target.
    Connect {
        #[arg(long)]
        node: String,
        #[arg(long)]
        url: String,
        #[arg(long = "credential-file")]
        token_file: PathBuf,
        #[arg(long)]
        allow_private_http: bool,
    },
    /// Add, prefer or remove explicit paths for one authorized device.
    Paths {
        #[command(subcommand)]
        action: Paths,
    },
    /// Keep this node's configured peer, desktop and network services running without a Workspace.
    Serve,
    /// Pair devices with a one-time link or QR code (iroh network).
    Pair {
        #[command(subcommand)]
        action: transport_iroh::PairCommand,
    },
    /// CLI/MCP calls go to the configured target; never automatically retry through the gateway.
    Call {
        #[arg(long)]
        node: String,
        #[command(subcommand)]
        action: Action,
    },
}

#[derive(Debug, Subcommand)]
pub enum Paths {
    /// Verify a new address with the same target grant before saving it.
    Add {
        #[arg(long)]
        node: String,
        #[arg(long)]
        url: String,
        #[arg(long = "credential-file")]
        token_file: PathBuf,
        #[arg(long)]
        allow_private_http: bool,
    },
    /// Use this path first for new calls and attachments.
    Prefer {
        #[arg(long)]
        node: String,
        #[arg(long)]
        url: String,
    },
    /// Remove one path, keeping at least one connection to the device.
    Remove {
        #[arg(long)]
        node: String,
        #[arg(long)]
        url: String,
    },
}

#[derive(Debug, Subcommand)]
pub enum Action {
    Nodes,
    /// Typed Computer Use command; omitted means status. Input requires an acquired lease.
    Computer {
        #[arg(long)]
        command: Option<String>,
    },
    /// Computer Use MCP bound to this explicitly selected device.
    ComputerMcp,
    /// Browser status or emergency stop as typed JSON; omitted means status.
    Browser {
        #[arg(long)]
        command: Option<String>,
    },
    /// Official Chrome DevTools MCP bound to this explicitly selected device.
    BrowserMcp,
    /// Print an ephemeral loopback CDP WebSocket URL; keep running until Ctrl+C.
    BrowserProxy,
    Exec {
        #[arg(long)]
        cwd: Option<String>,
        #[arg(long, default_value_t = 60)]
        timeout_secs: u64,
        #[arg(long)]
        detach: bool,
        #[arg(required = true, trailing_var_arg = true)]
        command: Vec<String>,
    },
    Job {
        id: String,
    },
    Cancel {
        id: String,
    },
    Mcp,
    Sessions {
        #[command(subcommand)]
        action: Sessions,
    },
}

#[derive(Debug, Subcommand)]
pub enum Sessions {
    List,
    Create {
        #[arg(long)]
        name: String,
        #[arg(long)]
        cwd: Option<String>,
    },
    End {
        id: String,
    },
    Remove {
        id: String,
    },
}

pub async fn run(path: PathBuf, command: Command) -> Result<()> {
    match command {
        Command::Identity => client::print(Config::update(&path, |_| Ok(()))?.public_view()),
        Command::Grant {
            node,
            token_file,
            exec,
            terminals,
            desktop,
            computer,
            browser,
            require_verified: _,
            allow_unverified,
            inbound,
        } => {
            ensure!(valid_node_id(&node), "invalid caller node ID");
            ensure!(
                exec || terminals || desktop || computer || browser,
                "choose --exec, --terminals, --desktop, --computer and/or --browser"
            );
            let token = secrets::token();
            let value = Config::update(&path, |value| {
                let parent = |p: &Path| {
                    p.parent()
                        .filter(|p| !p.as_os_str().is_empty())
                        .unwrap_or(Path::new("."))
                        .to_path_buf()
                };
                std::fs::create_dir_all(parent(&token_file))?;
                ensure!(
                    std::fs::canonicalize(parent(&path))?
                        != std::fs::canonicalize(parent(&token_file))?
                        || path.file_name() != token_file.file_name(),
                    "credential output must not replace the peer configuration"
                );
                ensure!(node != value.node_id, "cannot grant this node to itself");
                ensure!(
                    !value.grants.contains_key(&node),
                    "caller already granted; revoke before rotating its credential"
                );
                ensure!(value.grants.len() < 128, "peer limit reached");
                secrets::write_private(&token_file, format!("{token}\n").as_bytes(), false)?;
                let mut grant = Grant::issue(
                    &token,
                    Permissions {
                        exec,
                        terminals,
                        projects: false,
                        desktop,
                        computer,
                        browser,
                        messages: false,
                        activity: false,
                        spaces: false,
                        llm: false,
                        vault: false,
                    },
                );
                grant.require_verified = !allow_unverified;
                grant.inbound = inbound.into();
                value.grants.insert(node, grant);
                Ok(())
            })?;
            client::print(value.public_view());
        }
        Command::Inbound { node, policy } => client::print(
            agent_workspace_runtime::peers::Store::new(path.clone())
                .manage(agent_workspace_runtime::peers::Command::Inbound {
                    node,
                    policy: policy.into(),
                })
                .await?,
        ),
        Command::Verify { node, code } => client::print(
            agent_workspace_runtime::peers::Store::new(path.clone())
                .manage(agent_workspace_runtime::peers::Command::Verify { node, code })
                .await?,
        ),
        Command::Revoke { node } => client::print(
            Config::update(&path, |value| {
                ensure!(
                    value.grants.remove(&node).is_some(),
                    "caller is not granted"
                );
                Ok(())
            })?
            .public_view(),
        ),
        Command::Computer {
            address,
            token_file,
        } => client::print(
            agent_workspace_runtime::peers::Store::new(path.clone())
                .manage(agent_workspace_runtime::peers::Command::ComputerSharing {
                    computer: address.map(|address| {
                        use agent_workspace_runtime::peers::computer::Provider;
                        match token_file {
                            Some(file) => Provider::http_with_token(address, file),
                            None => Provider::http(address),
                        }
                    }),
                })
                .await?,
        ),
        Command::ComputerOwner { command } => client::print(
            agent_workspace_runtime::peers::Store::new(path.clone())
                .manage(agent_workspace_runtime::peers::Command::ComputerOwner {
                    command: serde_json::from_str(&command)
                        .context("invalid Computer Use owner command")?,
                })
                .await?,
        ),
        Command::Allow { node, computer } => {
            ensure!(computer, "choose what to allow (--computer)");
            let value = Config::update(&path, |c| {
                let grant = c
                    .grants
                    .get_mut(&node)
                    .context("this device has no grant for that node")?;
                grant.permissions.computer = true;
                Ok(())
            })?;
            client::print(value.public_view())
        }
        Command::Browser { address, profile } => client::print(
            agent_workspace_runtime::peers::Store::new(path.clone())
                .manage(agent_workspace_runtime::peers::Command::BrowserSharing {
                    browser: match (address, profile) {
                        (Some(address), _) => Some(
                            agent_workspace_runtime::peers::browser::Provider::at(address),
                        ),
                        (None, Some(dir)) => {
                            Some(agent_workspace_runtime::peers::browser::Provider::Profile {
                                user_data_dir: std::path::absolute(dir)?,
                            })
                        }
                        (None, None) => None,
                    },
                })
                .await?,
        ),
        Command::BrowserOwner { command } => client::print(
            agent_workspace_runtime::peers::Store::new(path.clone())
                .manage(agent_workspace_runtime::peers::Command::BrowserOwner {
                    command: serde_json::from_str(&command)
                        .context("invalid browser owner command")?,
                })
                .await?,
        ),
        Command::Desktop { address, protocol } => client::print(
            Config::update(&path, |config| {
                config.desktop =
                    address.map(|address| agent_workspace_runtime::peers::config::Desktop {
                        address,
                        protocol: if protocol == "selkies" {
                            agent_workspace_runtime::peers::config::DesktopProtocol::Selkies
                        } else {
                            agent_workspace_runtime::peers::config::DesktopProtocol::Tailremote
                        },
                    });
                config.desktop_epoch = config
                    .desktop_epoch
                    .checked_add(1)
                    .context("desktop generation exhausted")?;
                Ok(())
            })?
            .public_view(),
        ),
        Command::Listen {
            address,
            allow_private_http,
        } => client::print(
            Config::update(&path, |value| {
                let listener = Listener {
                    address,
                    allow_insecure: allow_private_http,
                };
                listener.validate()?;
                value.listener = Some(listener);
                Ok(())
            })?
            .public_view(),
        ),
        Command::Disable => client::print(
            Config::update(&path, |value| {
                value.listener = None;
                Ok(())
            })?
            .public_view(),
        ),
        Command::Connect {
            node,
            url,
            token_file,
            allow_private_http,
        } => {
            ensure!(valid_node_id(&node), "invalid target node ID");
            secrets::read_token(&token_file)?;
            let route = Route {
                target_identity: None,
                config_path: None,
                alternatives: vec![],
                url,
                token_file: std::fs::canonicalize(token_file)?,
                allow_insecure: allow_private_http,
                local_forward_lock: None,
            };
            route.api(&node)?;
            client::print(
                Config::update(&path, |value| {
                    let pinned = value
                        .routes
                        .get(&node)
                        .and_then(|old| old.target_identity.clone());
                    value.routes.insert(
                        node,
                        Route {
                            target_identity: pinned,
                            ..route
                        },
                    );
                    Ok(())
                })?
                .public_view(),
            );
        }
        Command::Paths { action } => {
            use agent_workspace_runtime::peers::{Command as PeerCommand, Store};
            let command = match action {
                Paths::Add {
                    node,
                    url,
                    token_file,
                    allow_private_http,
                } => PeerCommand::AddPath {
                    node,
                    url,
                    token: secrets::read_token(&token_file)?,
                    allow_private_http,
                },
                Paths::Prefer { node, url } => PeerCommand::PreferPath { node, url },
                Paths::Remove { node, url } => PeerCommand::RemovePath { node, url },
            };
            client::print(Store::new(path).manage(command).await?);
        }
        Command::Serve => serve(&path).await?,
        Command::Pair { action } => transport_iroh::run(path.clone(), action).await?,
        Command::Call { node, action } => call(&path, &node, action).await?,
    }
    Ok(())
}

async fn serve(path: &Path) -> Result<()> {
    let _lock = service_lock(path)?;
    let stop = CancellationToken::new();
    let signal = stop.clone();
    tokio::spawn(async move {
        agent_workspace_runtime::shutdown_signal().await;
        signal.cancel();
    });
    let state = std::path::absolute(path.parent().unwrap_or(Path::new(".")))?;
    let engine = Engine::hosted(home()?, state).await;
    let slots = Arc::new(tokio::sync::Semaphore::new(MAX_PARALLEL));
    let started = async {
        Config::update(path, |_| Ok(()))?;
        if let Some(running) =
            start(path.into(), engine.clone(), slots.clone(), stop.clone()).await?
        {
            Ok(running)
        } else {
            start_node(path.into(), engine.clone(), slots, stop.clone()).await
        }
    }
    .await;
    let result = match started {
        Ok(running) => {
            let desktop_service = crate::desktop_service::Service::start(path.into(), stop.clone());
            let browser_service = agent_workspace_runtime::peers::browser::manager::Service::start(
                path.into(),
                stop.clone().cancelled_owned(),
            );
            let network = crate::network::Service::start(
                path.into(),
                running.network_endpoint(),
                stop.clone(),
            );
            let iroh = transport_iroh::Service::start(
                path.into(),
                running.network_endpoint(),
                running.mesh_router(),
                stop.clone(),
            )
            .await;
            let result = running.wait().await;
            stop.cancel();
            tokio::join!(
                iroh.shutdown(),
                network.shutdown(),
                desktop_service.shutdown(),
                browser_service.shutdown()
            );
            result
        }
        Err(error) => Err(error),
    };
    stop.cancel();
    engine.shutdown().await;
    result
}

pub(crate) fn home() -> Result<PathBuf> {
    #[cfg(windows)]
    if crate::windows_session::is_service_session()
        && let Some(dir) = crate::windows_session::owner_profile_dir()
    {
        return Ok(dir);
    }
    Ok(std::env::var_os("HOME")
        .or_else(|| std::env::var_os("USERPROFILE"))
        .map(PathBuf::from)
        .unwrap_or(std::env::current_dir()?))
}

pub(crate) fn service_lock(path: &Path) -> Result<std::fs::File> {
    if let Some(parent) = path.parent() {
        std::fs::create_dir_all(parent)?;
    }
    let file = std::fs::OpenOptions::new()
        .read(true)
        .write(true)
        .create(true)
        .truncate(false)
        .open(path.with_extension("service.lock"))?;
    fs2::FileExt::try_lock_exclusive(&file).map_err(|_| {
        anyhow::anyhow!("a direct node service is already running with this identity")
    })?;
    Ok(file)
}

async fn call(path: &Path, node: &str, action: Action) -> Result<()> {
    ensure!(valid_node_id(node), "invalid target node ID");
    let configuration = Config::read(path)?;
    let route = configuration
        .routes
        .get(node)
        .ok_or_else(|| anyhow::anyhow!("configure this target with 'peer connect'"))?;
    let api = route.api(node)?;
    let value = match action {
        Action::Nodes => api.probe().await?,
        Action::Computer { command } => {
            let request =
                serde_json::from_str(command.as_deref().unwrap_or("{\"operation\":\"status\"}"))
                    .context("invalid Computer Use command")?;
            agent_workspace_runtime::peers::Store::new(path.into())
                .computer(node, request)
                .await?
        }
        Action::ComputerMcp => {
            client::computer_mcp(
                agent_workspace_runtime::peers::Store::new(path.into()),
                vec![agent_workspace_runtime::peers::computer::Target {
                    node: node.into(),
                    label: node.into(),
                    virtual_space: false,
                }],
            )
            .await?;
            return Ok(());
        }
        Action::Browser { command } => {
            let request =
                serde_json::from_str(command.as_deref().unwrap_or("{\"operation\":\"status\"}"))
                    .context("invalid browser command")?;
            agent_workspace_runtime::peers::Store::new(path.into())
                .browser(node, request)
                .await?
        }
        Action::BrowserMcp | Action::BrowserProxy => {
            browser_proxy::run(
                path.into(),
                node.into(),
                matches!(action, Action::BrowserMcp),
            )
            .await?;
            return Ok(());
        }
        Action::Job { id } => api.get(&client::job_path(&id)?).await?,
        Action::Cancel { id } => {
            api.post(&format!("{}/cancel", client::job_path(&id)?), json!({}))
                .await?
        }
        Action::Mcp => {
            client::mcp(api).await?;
            return Ok(());
        }
        Action::Exec {
            cwd,
            timeout_secs,
            detach,
            mut command,
        } => {
            let result = api
                .execute(
                    node,
                    ExecRequest {
                        program: command.remove(0),
                        args: command,
                        cwd,
                        env: Default::default(),
                        timeout_secs,
                    },
                    detach,
                )
                .await?;
            let success = detach || (result["outcome"] == "exited" && result["exit_code"] == 0);
            client::print(result);
            ensure!(success, "direct command failed");
            return Ok(());
        }
        Action::Sessions { action } => {
            let command = match action {
                Sessions::List => json!({"operation":"list"}),
                Sessions::Create { name, cwd } => {
                    json!({"operation":"create","name":name,"cwd":cwd})
                }
                Sessions::End { id } => json!({"operation":"end","id":id}),
                Sessions::Remove { id } => json!({"operation":"remove","id":id}),
            };
            api.post(&format!("/api/v1/nodes/{node}/terminal/sessions"), command)
                .await?
        }
    };
    client::print(value);
    Ok(())
}

#[derive(Clone, Copy, Debug, clap::ValueEnum)]
pub enum InboundPolicy {
    Accept,
    Hold,
    Refuse,
}
impl From<InboundPolicy> for agent_workspace_runtime::peers::config::Inbound {
    fn from(value: InboundPolicy) -> Self {
        match value {
            InboundPolicy::Accept => Self::Accept,
            InboundPolicy::Hold => Self::Hold,
            InboundPolicy::Refuse => Self::Refuse,
        }
    }
}
