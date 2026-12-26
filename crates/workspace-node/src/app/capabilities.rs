//! Local capability providers for the App API: detection, OS permissions and the
//! sharing switch, for terminal, desktop (VNC), Computer Use (cua-driver) and the
//! managed browser. Peer grants still decide which device may use each one.
use super::{error, unavailable};
use crate::desktop_service;
use agent_workspace_runtime::{
    config as secrets,
    peers::{
        self,
        browser::{self, Provider, manager},
        computer::{self, ProviderKind, cua},
        config::{Config, Desktop, DesktopProtocol},
    },
};
use anyhow::{Context, Result, ensure};
use cranibox_contracts::app::{
    AppError, Capabilities, CapabilityAction, CapabilityId, CapabilityItem, CapabilityPermission,
    CapabilityProvider, CapabilitySharing, InstallPlan, InstallReq, PermissionId, PermissionState,
    Platform,
};
use serde::{Deserialize, Serialize};
use serde_json::{Value, json};
use std::{
    io::Read,
    path::{Path, PathBuf},
    process::Stdio,
    time::{Duration, Instant, SystemTime, UNIX_EPOCH},
};
use tokio::{process::Command, sync::Mutex, task::JoinHandle};

const PLAN_TTL: Duration = Duration::from_secs(600);
const INSTALL_TIMEOUT: Duration = Duration::from_secs(900);
const PRIVACY_SCREEN_CAPTURE: &str =
    "x-apple.systempreferences:com.apple.preference.security?Privacy_ScreenCapture";
const PRIVACY_ACCESSIBILITY: &str =
    "x-apple.systempreferences:com.apple.preference.security?Privacy_Accessibility";

/// What the capability layer needs from the running node.
#[async_trait::async_trait]
pub trait Host: Send + Sync {
    fn config_path(&self) -> &Path;
    async fn desktop(&self, command: desktop_service::Command) -> Result<Value>;
    async fn browser(&self, command: manager::Command) -> Result<Value>;
    async fn peers(&self, command: peers::Command) -> Result<Value>;
}
#[async_trait::async_trait]
impl Host for crate::local::LocalNode {
    fn config_path(&self) -> &Path {
        crate::local::LocalNode::config_path(self)
    }
    async fn desktop(&self, command: desktop_service::Command) -> Result<Value> {
        self.manage_desktop_service(command).await
    }
    async fn browser(&self, command: manager::Command) -> Result<Value> {
        self.manage_browser_service(command).await
    }
    async fn peers(&self, command: peers::Command) -> Result<Value> {
        self.manage_peers(command).await
    }
}

pub fn platform() -> Platform {
    if cfg!(target_os = "macos") {
        Platform::Macos
    } else if cfg!(windows) {
        Platform::Windows
    } else {
        Platform::Linux
    }
}
fn now() -> u64 {
    SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map_or(0, |d| d.as_secs())
}
fn conflict(message: impl Into<String>) -> AppError {
    error(409, "conflict", message)
}
fn failed(e: anyhow::Error) -> AppError {
    error(409, "failed", format!("{e:#}"))
}

/// Reviewed-plan → single-execution installation of cua-driver.
struct Plan {
    id: String,
    created: Instant,
    command: String,
}
#[derive(Clone, Copy, Default, Deserialize, Serialize, PartialEq, Eq, Debug)]
#[serde(rename_all = "snake_case")]
enum Phase {
    #[default]
    Idle,
    Running,
    Succeeded,
    Failed,
    Interrupted,
}
#[derive(Default, Deserialize, Serialize)]
#[serde(deny_unknown_fields)]
struct Record {
    phase: Phase,
    error: Option<String>,
}
struct Setup {
    path: PathBuf,
    record: Record,
    plan: Option<Plan>,
    task: Option<JoinHandle<Result<()>>>,
}
/// The exact command `install` runs, as shown for review.
pub fn install_command() -> Result<String> {
    if cua::embedded::active() {
        return Ok(cua::embedded::plan().join("\n"));
    }
    ensure!(
        !cfg!(windows),
        "Install cua-driver on Windows with its PowerShell installer (https://cua.ai/docs/cua-driver/quickstart)."
    );
    Ok(format!(
        "/bin/bash -c \"$(curl -fsSL {})\"",
        cua::INSTALL_URL
    ))
}
impl Setup {
    fn new(peers: &Path) -> Self {
        let path = peers.with_file_name("cua-setup.json");
        let mut record = match std::fs::File::open(&path) {
            Err(e) if e.kind() == std::io::ErrorKind::NotFound => Record::default(),
            result => result
                .ok()
                .and_then(|file| {
                    let mut bytes = Vec::new();
                    file.take(8193).read_to_end(&mut bytes).ok()?;
                    (bytes.len() <= 8192).then_some(bytes)
                })
                .and_then(|bytes| serde_json::from_slice(&bytes).ok())
                .unwrap_or_else(|| Record {
                    phase: Phase::Interrupted,
                    error: Some("The previous cua-driver installation record is unreadable. Check ~/.cua-driver before reviewing a new plan.".into()),
                }),
        };
        if record.phase == Phase::Running {
            record.phase = Phase::Interrupted;
            record.error = Some("The node restarted during cua-driver installation. Check ~/.cua-driver before reviewing a new plan.".into());
        }
        Self {
            path,
            record,
            plan: None,
            task: None,
        }
    }
    fn running(&self) -> bool {
        self.task.is_some()
    }
    fn review(&mut self) -> Result<InstallPlan> {
        ensure!(
            !self.running(),
            "cua-driver installation is already running."
        );
        self.plan = None;
        let command = install_command()?;
        let id = uuid::Uuid::new_v4().to_string();
        let expires_at = now() + PLAN_TTL.as_secs();
        self.plan = Some(Plan {
            id: id.clone(),
            created: Instant::now(),
            command: command.clone(),
        });
        let (commands, url) = if cua::embedded::active() {
            (cua::embedded::plan(), cua::embedded::url())
        } else {
            (vec![command], cua::INSTALL_URL.into())
        };
        Ok(InstallPlan {
            plan_id: id,
            commands,
            url: Some(url),
            expires_at,
        })
    }
    /// Consume the reviewed plan, whether or not the work can start.
    fn begin(
        &mut self,
        id: &str,
        work: impl FnOnce(String) -> JoinHandle<Result<()>>,
    ) -> Result<()> {
        ensure!(
            !self.running(),
            "cua-driver installation is already running."
        );
        let plan = self
            .plan
            .take()
            .context("Review a new cua-driver installation plan first.")?;
        ensure!(
            plan.id == id
                && plan.created.elapsed() < PLAN_TTL
                && Some(&plan.command) == install_command().ok().as_ref(),
            "The installation plan changed, expired or was already used. Review a new plan."
        );
        let record = Record {
            phase: Phase::Running,
            error: None,
        };
        // Without a journal no installer may start.
        secrets::write_private(&self.path, &serde_json::to_vec(&record)?, true)?;
        self.record = record;
        self.task = Some(work(plan.command));
        Ok(())
    }
    async fn reconcile(&mut self) {
        if !self.task.as_ref().is_some_and(|t| t.is_finished()) {
            return;
        }
        let result = self
            .task
            .take()
            .unwrap()
            .await
            .context("installation monitor stopped")
            .and_then(|r| r);
        self.record.phase = if result.is_ok() {
            Phase::Succeeded
        } else {
            Phase::Failed
        };
        self.record.error = result.err().map(|e| format!("{e:#}"));
        if serde_json::to_vec(&self.record)
            .map_err(anyhow::Error::from)
            .and_then(|b| secrets::write_private(&self.path, &b, true))
            .is_err()
        {
            self.record.error =
                Some("cua-driver installation finished, but its result could not be saved.".into());
        }
    }
}
impl Drop for Setup {
    fn drop(&mut self) {
        if let Some(task) = self.task.take() {
            task.abort();
        }
    }
}
async fn install(command: String) -> Result<()> {
    if cua::embedded::active() {
        return cua::embedded::install().await;
    }
    // A user-level installer: it may outlive a stopped node, like other system installers.
    let mut child = Command::new("/bin/bash")
        .args(["-c", &command])
        .stdin(Stdio::null())
        .stdout(Stdio::null())
        .stderr(Stdio::null())
        .kill_on_drop(false)
        .spawn()
        .context("start the cua-driver installer")?;
    let status = tokio::time::timeout(INSTALL_TIMEOUT, child.wait())
        .await
        .context("The cua-driver installer is still running; check it before retrying.")??;
    ensure!(
        status.success(),
        "The cua-driver installer failed (exit {}).",
        status.code().map_or("unknown".into(), |c| c.to_string())
    );
    ensure!(
        cua::locate().is_some(),
        "The installer finished but cua-driver was not found on PATH, in ~/.local/bin or /Applications."
    );
    Ok(())
}

pub struct Service {
    setup: Mutex<Setup>,
    /// One owner action at a time; status reads never wait for it.
    actions: Mutex<()>,
    /// The last desktop server that answered. Selkies refuses a reconnect within about a
    /// second (close 4029), so an action right after a status read must not probe again.
    desktop_seen: std::sync::Mutex<Option<(Instant, Desktop)>>,
}
impl Service {
    pub fn new(peers: &Path) -> Self {
        Self {
            setup: Mutex::new(Setup::new(peers)),
            actions: Mutex::new(()),
            desktop_seen: Default::default(),
        }
    }
    pub async fn list(&self, host: &dyn Host) -> Result<Capabilities, AppError> {
        let config = Config::read(host.config_path()).map_err(unavailable)?;
        let grants = fresh_grants().await;
        let (desktop, computer, browser) = tokio::join!(
            self.desktop(host, &config, grants),
            self.computer(&config, grants),
            self.browser(host, &config)
        );
        Ok(Capabilities {
            platform: platform(),
            items: vec![terminal(&config), desktop, computer, browser],
        })
    }
    async fn item(&self, host: &dyn Host, id: CapabilityId) -> Result<CapabilityItem, AppError> {
        let config = Config::read(host.config_path()).map_err(unavailable)?;
        Ok(match id {
            CapabilityId::Terminal => terminal(&config),
            CapabilityId::Desktop => self.desktop(host, &config, fresh_grants().await).await,
            CapabilityId::Computer => self.computer(&config, fresh_grants().await).await,
            CapabilityId::Browser => self.browser(host, &config).await,
        })
    }
    /// `POST /capabilities/{id}/{action}`: the updated item, or an [`InstallPlan`].
    pub async fn act(
        &self,
        host: &dyn Host,
        id: CapabilityId,
        action: CapabilityAction,
        body: Value,
    ) -> Result<Value, AppError> {
        let _serial = self.actions.lock().await;
        let item = self.item(host, id).await?;
        if action != CapabilityAction::Refresh && !item.actions.contains(&action) {
            return Err(conflict(
                "This action does not apply in the current state; refresh and retry.",
            ));
        }
        let path = host.config_path().to_path_buf();
        use CapabilityAction::*;
        match (id, action) {
            (_, Refresh) => {}
            (CapabilityId::Computer, InstallPlan) => {
                let plan = self.setup.lock().await.review().map_err(failed)?;
                return serde_json::to_value(plan).map_err(unavailable);
            }
            (CapabilityId::Computer, Install) => {
                let req: InstallReq = serde_json::from_value(body)
                    .map_err(|_| error(400, "invalid", "Install requires a reviewed plan_id"))?;
                self.setup
                    .lock()
                    .await
                    .begin(&req.plan_id, |command| tokio::spawn(install(command)))
                    .map_err(failed)?;
            }
            (CapabilityId::Computer, Start) => {
                cua::start_daemon(&driver()?).await.map_err(failed)?;
            }
            (CapabilityId::Computer, Stop) => {
                cua::driver().stop().await;
                cua::stop_daemon(&driver()?).await.map_err(failed)?;
            }
            (CapabilityId::Computer, Enable) => {
                // One switch: sharing starts the driver instead of asking for it first.
                let program = driver()?;
                if !cua::daemon_running(&program).await {
                    cua::start_daemon(&program).await.map_err(failed)?;
                }
                let ready = computer::bridge(
                    &computer::Provider::cua(),
                    json!({"action":"status"}),
                    "local-owner",
                )
                .await
                .map_err(failed)?;
                if ready["backend_available"] != true {
                    return Err(conflict(
                        "cua-driver is not answering; start it in your desktop session, then retry.",
                    ));
                }
                host.peers(peers::Command::ComputerSharing {
                    computer: Some(computer::Provider::cua()),
                })
                .await
                .map_err(failed)?;
            }
            (CapabilityId::Computer, Disable) => {
                host.peers(peers::Command::ComputerSharing { computer: None })
                    .await
                    .map_err(failed)?;
                cua::driver().stop().await;
            }
            (CapabilityId::Computer, RequestPermissions) => {
                let which = body.get("permission").and_then(Value::as_str);
                request_permissions(Some(&driver()?), which)
                    .await
                    .map_err(failed)?;
            }
            (CapabilityId::Computer, ResetPermissions) => {
                let which = body.get("permission").and_then(Value::as_str);
                reset_permissions(which).await.map_err(failed)?;
                request_permissions(Some(&driver()?), which)
                    .await
                    .map_err(failed)?;
            }
            (CapabilityId::Desktop, RequestPermissions) => {
                let which = body.get("permission").and_then(Value::as_str);
                request_permissions(None, which).await.map_err(failed)?;
            }
            (CapabilityId::Desktop, ResetPermissions) => {
                let which = body.get("permission").and_then(Value::as_str);
                reset_permissions(which).await.map_err(failed)?;
                request_permissions(None, which).await.map_err(failed)?;
            }
            (CapabilityId::Computer, OpenSettings) | (CapabilityId::Desktop, OpenSettings) => {
                let which = body.get("permission").and_then(Value::as_str);
                open(privacy_settings_url(which)).await.map_err(failed)?
            }
            (CapabilityId::Desktop, Start) => {
                let status = host
                    .desktop(desktop_service::Command::Status {})
                    .await
                    .map_err(failed)?;
                host.desktop(desktop_service::Command::Start {
                    port: status["port"]
                        .as_u64()
                        .and_then(|p| p.try_into().ok())
                        .unwrap_or(0),
                })
                .await
                .map_err(failed)?;
            }
            (CapabilityId::Desktop, Stop) => {
                host.desktop(desktop_service::Command::Stop {})
                    .await
                    .map_err(failed)?;
            }
            (CapabilityId::Desktop, Enable) => {
                if desktop_service::Provider::current() == desktop_service::Provider::Tailremote {
                    host.desktop(desktop_service::Command::Start { port: 0 })
                        .await
                        .map_err(failed)?;
                } else {
                    let desktop = match self.detected_desktop(host).await {
                        Some(desktop) => desktop,
                        None => {
                            tokio::time::sleep(Duration::from_millis(1500)).await;
                            match self.detected_desktop(host).await {
                                Some(desktop) => desktop,
                                None => {
                                    return Err(conflict(self.desktop_probe_report(host).await));
                                }
                            }
                        }
                    };
                    share_desktop(&path, Some(desktop)).map_err(failed)?;
                }
            }
            (CapabilityId::Desktop, Disable) => {
                let status = host.desktop(desktop_service::Command::Status {}).await.ok();
                if status.as_ref().is_some_and(|s| s["running"] == true) {
                    host.desktop(desktop_service::Command::Stop {})
                        .await
                        .map_err(failed)?;
                } else {
                    share_desktop(&path, None).map_err(failed)?;
                }
            }
            (CapabilityId::Browser, Start) => {
                host.browser(manager::Command::Start { browser: None })
                    .await
                    .map_err(failed)?;
            }
            (CapabilityId::Browser, Stop) => {
                host.browser(manager::Command::Stop {})
                    .await
                    .map_err(failed)?;
            }
            (CapabilityId::Browser, UseProfile) => {
                let (kind, dir) = pick_profile()
                    .ok_or_else(|| conflict("Install Google Chrome 144 or later first."))?;
                if profile_major(&dir).is_some_and(|v| v < MIN_PROFILE_CHROME) {
                    return Err(conflict(format!(
                        "Update the browser to Chrome {MIN_PROFILE_CHROME} or later, then retry."
                    )));
                }
                if browser::active_port(&dir).is_err() {
                    let _ = open_inspect(kind).await;
                    return Err(conflict(format!(
                        "In your browser, allow remote debugging at {INSPECT_URL}, keep the browser open, then retry."
                    )));
                }
                if host
                    .browser(manager::Command::Status {})
                    .await
                    .is_ok_and(|s| s["enabled"] == true)
                {
                    host.browser(manager::Command::Stop {})
                        .await
                        .map_err(failed)?;
                }
                host.peers(peers::Command::BrowserSharing {
                    browser: Some(Provider::Profile { user_data_dir: dir }),
                })
                .await
                .map_err(failed)?;
            }
            (CapabilityId::Browser, OpenSettings) => {
                let kind = match &Config::read(&path).ok().and_then(|c| c.browser) {
                    Some(Provider::Profile { user_data_dir }) => profile_kind(user_data_dir),
                    _ => "chrome",
                };
                open_inspect(kind)
                    .await
                    .map_err(|_| conflict(format!("Open {INSPECT_URL} in your browser.")))?;
            }
            (CapabilityId::Browser, Disable) => {
                host.peers(peers::Command::BrowserSharing { browser: None })
                    .await
                    .map_err(failed)?;
            }
            _ => return Err(conflict("This action does not apply to this capability.")),
        }
        serde_json::to_value(self.item(host, id).await?).map_err(unavailable)
    }

    /// The desktop server to share: macOS Screen Sharing, else a detected Selkies or VNC.
    /// Why no desktop server was found, with what each candidate answered.
    async fn desktop_probe_report(&self, host: &dyn Host) -> String {
        let mut report = String::from(
            "No desktop server answers on this device; turn on screen sharing, then retry.",
        );
        match host.desktop(desktop_service::Command::Discover {}).await {
            Ok(found) => {
                for failure in found["failures"].as_array().into_iter().flatten().take(6) {
                    report.push_str(&format!(
                        "\n{} ({}): {}",
                        failure["address"].as_str().unwrap_or("?"),
                        failure["protocol"].as_str().unwrap_or("?"),
                        failure["error"].as_str().unwrap_or("?")
                    ));
                }
            }
            Err(error) => report.push_str(&format!("\nDiscovery failed: {error:#}")),
        }
        report
    }
    async fn detected_desktop(&self, host: &dyn Host) -> Option<Desktop> {
        if let Some((_, desktop)) = self
            .desktop_seen
            .lock()
            .unwrap()
            .clone()
            .filter(|(seen, _)| seen.elapsed() < Duration::from_secs(10))
        {
            return Some(desktop);
        }
        let found = host
            .desktop(desktop_service::Command::Discover {})
            .await
            .ok()?;
        let services: Vec<Desktop> = found["services"]
            .as_array()?
            .iter()
            .filter_map(|s| {
                Some(Desktop {
                    address: s["address"].as_str()?.parse().ok()?,
                    protocol: serde_json::from_value(s["protocol"].clone()).ok()?,
                })
            })
            .collect();
        let desktop = services
            .iter()
            .find(|d| d.protocol == DesktopProtocol::Tailremote)
            .or_else(|| {
                services
                    .iter()
                    .find(|d| d.protocol == DesktopProtocol::Selkies)
            })
            .or(services.first())
            .cloned()?;
        *self.desktop_seen.lock().unwrap() = Some((Instant::now(), desktop.clone()));
        Some(desktop)
    }
    async fn desktop(&self, host: &dyn Host, config: &Config, grants: Grants) -> CapabilityItem {
        use CapabilityAction::*;
        let shared = config.desktop.as_ref();
        let sharing = CapabilitySharing {
            enabled: shared.is_some(),
            address: shared.map(|d| d.address.to_string()),
            mode: None,
        };
        let status = host
            .desktop(desktop_service::Command::Status {})
            .await
            .unwrap_or_else(|e| json!({"error":format!("{e:#}")}));
        let provider = desktop_service::Provider::current();
        let managed_running = status["running"] == true;
        let external = if provider == desktop_service::Provider::Tailremote || managed_running {
            None
        } else {
            self.detected_desktop(host).await
        };
        let installed = status["installed"] == true || external.is_some();
        let permissions =
            if provider == desktop_service::Provider::Tailremote && cfg!(target_os = "macos") {
                macos_permissions(grants, cua::embedded::current_permissions())
            } else {
                vec![]
            };
        let screen_denied = permissions
            .iter()
            .any(|p| p.id == PermissionId::ScreenRecording && p.state == PermissionState::Denied);
        let accessibility_denied = permissions
            .iter()
            .any(|p| p.id == PermissionId::Accessibility && p.state == PermissionState::Denied);
        let mut actions = vec![];
        if provider == desktop_service::Provider::Tailremote {
            if managed_running || sharing.enabled {
                actions.push(Stop);
                actions.push(Disable);
            } else {
                actions.push(Start);
                actions.push(Enable);
            }
            if cfg!(target_os = "macos") {
                actions.extend([RequestPermissions, OpenSettings]);
                if cua::embedded::active() {
                    actions.push(ResetPermissions);
                }
            }
        } else {
            if sharing.enabled {
                actions.push(Disable);
            } else if external.is_some() {
                actions.push(Enable);
            }
        }
        actions.push(Refresh);
        let perm_error = if screen_denied && accessibility_denied {
            Some("Enable the missing Cranibox permissions in System Settings.".into())
        } else if screen_denied {
            Some("Enable Screen Recording for Cranibox in System Settings.".into())
        } else if accessibility_denied {
            Some("Grant Accessibility to Cranibox in System Settings to allow remote mouse and keyboard control.".into())
        } else {
            None
        };
        CapabilityItem {
            id: CapabilityId::Desktop,
            provider: CapabilityProvider {
                kind: match provider {
                    desktop_service::Provider::Tailremote => "tailremote".into(),
                    desktop_service::Provider::Selkies => "selkies".into(),
                },
                installed,
                running: managed_running || external.is_some(),
                version: None,
                detail: external
                    .map(|d| format!("Selkies desktop server on {}", d.address))
                    .or_else(|| {
                        if provider == desktop_service::Provider::Tailremote {
                            Some(if managed_running {
                                format!(
                                    "Embedded TailRemote on {}",
                                    status["address"].as_str().unwrap_or("loopback")
                                )
                            } else {
                                "Embedded native TailRemote desktop engine (ready to start)".into()
                            })
                        } else {
                            Some(
                                "Connect to an existing local Selkies server on 127.0.0.1:8082."
                                    .into(),
                            )
                        }
                    }),
            },
            permissions,
            sharing,
            actions,
            error: status["error"].as_str().map(str::to_owned).or(perm_error),
        }
    }
    async fn computer(&self, config: &Config, grants: Grants) -> CapabilityItem {
        use CapabilityAction::*;
        let mut setup = self.setup.lock().await;
        setup.reconcile().await;
        let installing = setup.running();
        let setup_error = setup.record.error.clone();
        drop(setup);
        if let Some(provider) = config
            .computer
            .as_ref()
            .filter(|p| p.kind == ProviderKind::Http)
        {
            let status = computer::bridge(provider, json!({"action":"status"}), "local-owner")
                .await
                .ok();
            return CapabilityItem {
                id: CapabilityId::Computer,
                provider: CapabilityProvider {
                    kind: "http".into(),
                    installed: true,
                    running: status
                        .as_ref()
                        .is_some_and(|s| s["backend_available"] == true),
                    version: None,
                    detail: Some("agent-desktop-bridge".into()),
                },
                permissions: not_required(),
                sharing: CapabilitySharing {
                    enabled: true,
                    address: provider.address.map(|a| a.to_string()),
                    mode: None,
                },
                actions: vec![Disable, Refresh],
                error: status
                    .is_none()
                    .then(|| "The Computer Use bridge is not answering.".into()),
            };
        }
        let program = cua::locate();
        let enabled = config.computer.is_some();
        let (version, running, permissions) = match &program {
            Some(program) => {
                let (version, running, permissions) = tokio::join!(
                    cua::version(program),
                    cua::daemon_running(program),
                    cua::permissions(program)
                );
                (version, running, permissions)
            }
            None => (None, false, None),
        };
        let permissions = if cfg!(target_os = "macos") {
            let running_grants = permissions.unwrap_or((None, None));
            if cua::embedded::active() {
                macos_permissions(grants, running_grants)
            } else {
                macos_permissions(running_grants, running_grants)
            }
        } else {
            not_required()
        };
        let mut actions = vec![];
        if program.is_none() {
            if !installing && install_command().is_ok() {
                actions.extend([InstallPlan, Install]);
            }
        } else {
            actions.push(if running { Stop } else { Start });
            actions.push(if enabled { Disable } else { Enable });
            if cfg!(target_os = "macos") {
                actions.extend([RequestPermissions, OpenSettings]);
                if cua::embedded::active() {
                    actions.push(ResetPermissions);
                }
            }
        }
        actions.push(Refresh);
        let missing = permissions
            .iter()
            .any(|p| p.state == PermissionState::Denied);
        CapabilityItem {
            id: CapabilityId::Computer,
            provider: CapabilityProvider {
                kind: if cua::embedded::active() {
                    "cua-embedded"
                } else {
                    "cua"
                }
                .into(),
                installed: program.is_some(),
                running,
                version,
                detail: if installing {
                    Some("Installing cua-driver…".into())
                } else {
                    program.map(|p| p.display().to_string())
                },
            },
            permissions,
            sharing: CapabilitySharing {
                enabled,
                address: None,
                mode: None,
            },
            actions,
            error: if missing {
                Some(if cua::embedded::active() {
                    "Enable the missing Cranibox permissions in System Settings.".into()
                } else {
                    "Grant Screen Recording and Accessibility to CuaDriver in System Settings, then reopen CuaDriver.".into()
                })
            } else if installing {
                None
            } else {
                setup_error
            },
        }
    }
    async fn browser(&self, host: &dyn Host, config: &Config) -> CapabilityItem {
        use CapabilityAction::*;
        let status = host
            .browser(manager::Command::Status {})
            .await
            .unwrap_or_else(|e| json!({"error":format!("{e:#}")}));
        let installed = status["candidates"]
            .as_array()
            .is_some_and(|c| !c.is_empty());
        let managed = status["enabled"] == true;
        // A managed browser the user quit (or that was closed with the node) keeps
        // its choice but is not running; it can be started again explicitly.
        let managed_running = managed && status["running"] == true;
        if let Some(Provider::Profile { user_data_dir }) = &config.browser {
            // The owner's own Chrome: signed in, prompts for each new controller.
            let found = config.browser.as_ref().unwrap().discover().await;
            let mut actions = vec![Disable];
            if found.is_err() {
                actions.push(OpenSettings);
            }
            actions.push(Refresh);
            return CapabilityItem {
                id: CapabilityId::Browser,
                provider: CapabilityProvider {
                    kind: profile_kind(user_data_dir).into(),
                    installed: true,
                    running: found.is_ok(),
                    version: found
                        .as_ref()
                        .ok()
                        .and_then(|(m, _)| m["version"].as_str().map(str::to_owned)),
                    detail: Some(user_data_dir.display().to_string()),
                },
                permissions: vec![],
                sharing: CapabilitySharing {
                    enabled: true,
                    address: None,
                    mode: Some("profile".into()),
                },
                actions,
                error: found.err().map(|_| {
                    format!(
                        "Open Chrome and allow remote debugging at {INSPECT_URL}; Chrome asks you to approve each new controller."
                    )
                }),
            };
        }
        let mut actions = vec![];
        if managed_running {
            actions.push(Stop);
        } else if installed {
            actions.push(Start);
        }
        if managed && !managed_running {
            actions.push(Stop);
        }
        if !browser::profile_candidates().is_empty() {
            actions.push(UseProfile);
        }
        if config.browser.is_some() && !managed {
            actions.push(Disable);
        }
        actions.push(Refresh);
        CapabilityItem {
            id: CapabilityId::Browser,
            provider: CapabilityProvider {
                kind: status["browser"].as_str().unwrap_or("chrome").into(),
                installed,
                running: status["ready"] == true,
                version: status["version"].as_str().map(str::to_owned),
                detail: status["executable"]
                    .as_str()
                    .map(str::to_owned)
                    .or_else(|| {
                        (!installed).then(|| {
                            "Install Google Chrome, Chromium, Microsoft Edge or Brave.".into()
                        })
                    }),
            },
            permissions: vec![],
            sharing: CapabilitySharing {
                enabled: config.browser.is_some(),
                address: config
                    .browser
                    .as_ref()
                    .and_then(Provider::address)
                    .map(|a| a.to_string()),
                mode: config
                    .browser
                    .as_ref()
                    .map(|_| if managed { "managed" } else { "address" }.into()),
            },
            actions,
            error: status["error"].as_str().map(str::to_owned),
        }
    }
}
/// Chrome's switch that lets local programs attach to the everyday profile.
const INSPECT_URL: &str = "chrome://inspect/#remote-debugging";
/// Chrome 144 added the remote-debugging permission for the default profile.
const MIN_PROFILE_CHROME: u32 = 144;
fn profile_kind(dir: &Path) -> &'static str {
    browser::profile_candidates()
        .into_iter()
        .find(|(_, p)| p == dir)
        .map_or("chrome", |(kind, _)| kind)
}
/// The profile to share: one with remote debugging already on, else the first.
fn pick_profile() -> Option<(&'static str, PathBuf)> {
    let candidates = browser::profile_candidates();
    candidates
        .iter()
        .find(|(_, p)| browser::active_port(p).is_ok())
        .or(candidates.first())
        .cloned()
}
fn profile_major(dir: &Path) -> Option<u32> {
    std::fs::read_to_string(dir.join("Last Version"))
        .ok()?
        .trim()
        .split('.')
        .next()?
        .parse()
        .ok()
}
/// Ask the running browser to open its remote-debugging page; Chromium forwards a
/// command-line URL to the open window, also for internal pages.
async fn open_inspect(kind: &str) -> Result<()> {
    let id = kind.split('-').next().unwrap_or(kind);
    let candidate = manager::detect()
        .into_iter()
        .find(|c| c.id == id)
        .context("browser executable not found")?;
    let mut child = Command::new(&candidate.path)
        .arg(INSPECT_URL)
        .stdin(Stdio::null())
        .stdout(Stdio::null())
        .stderr(Stdio::null())
        .spawn()?;
    tokio::spawn(async move {
        let _ = child.wait().await;
    });
    Ok(())
}
fn terminal(config: &Config) -> CapabilityItem {
    CapabilityItem {
        id: CapabilityId::Terminal,
        provider: CapabilityProvider {
            kind: "pty".into(),
            installed: true,
            running: true,
            version: None,
            detail: None,
        },
        permissions: vec![],
        sharing: CapabilitySharing {
            enabled: config.grants.values().any(|g| g.permissions.terminals),
            address: None,
            mode: None,
        },
        actions: vec![CapabilityAction::Refresh],
        error: None,
    }
}
type Grants = (Option<bool>, Option<bool>);

/// Probe in the app's responsibility chain without requesting either permission.
/// A long-lived capture process may still see its pre-grant preflight result.
async fn fresh_grants() -> Grants {
    if !cfg!(target_os = "macos") {
        return (None, None);
    }
    if !cua::embedded::active() {
        return cua::embedded::current_permissions();
    }
    let probe = async {
        let output = Command::new(std::env::current_exe().ok()?)
            .arg("--probe-macos-permissions")
            .stdin(Stdio::null())
            .stderr(Stdio::null())
            .kill_on_drop(true)
            .output()
            .await
            .ok()?;
        if !output.status.success() {
            return None;
        }
        serde_json::from_slice::<Grants>(&output.stdout).ok()
    };
    tokio::time::timeout(Duration::from_secs(2), probe)
        .await
        .ok()
        .flatten()
        .unwrap_or((None, None))
}

fn macos_permissions(fresh: Grants, running: Grants) -> Vec<CapabilityPermission> {
    let state = |grant, current| match (grant, current) {
        (Some(true), Some(false)) => PermissionState::RestartRequired,
        (Some(true), _) => PermissionState::Granted,
        (Some(false), _) => PermissionState::Denied,
        (None, _) => PermissionState::Unknown,
    };
    vec![
        CapabilityPermission {
            id: PermissionId::ScreenRecording,
            state: state(fresh.0, running.0),
        },
        CapabilityPermission {
            id: PermissionId::Accessibility,
            state: state(fresh.1, running.1),
        },
    ]
}

/// Only a confirmed denial should trigger a system prompt, even for a stale UI.
fn missing_permission(grants: Grants, which: Option<&str>) -> Option<Option<&'static str>> {
    match (
        grants.0 == Some(false) && which.is_none_or(|p| p == "screen_recording"),
        grants.1 == Some(false) && which.is_none_or(|p| p == "accessibility"),
    ) {
        (true, true) => Some(None),
        (true, false) => Some(Some("screen_recording")),
        (false, true) => Some(Some("accessibility")),
        (false, false) => None,
    }
}

fn privacy_settings_url(which: Option<&str>) -> &'static str {
    match which {
        Some("accessibility") => PRIVACY_ACCESSIBILITY,
        Some("screen_recording") => PRIVACY_SCREEN_CAPTURE,
        _ => {
            let (screen, accessibility) = cua::embedded::current_permissions();
            if screen == Some(true) && accessibility == Some(false) {
                PRIVACY_ACCESSIBILITY
            } else {
                PRIVACY_SCREEN_CAPTURE
            }
        }
    }
}
fn not_required() -> Vec<CapabilityPermission> {
    [PermissionId::ScreenRecording, PermissionId::Accessibility]
        .map(|id| CapabilityPermission {
            id,
            state: PermissionState::NotRequired,
        })
        .into()
}
/// Inside the app, its own bundle process asks: macOS adds the app to the Screen
/// Recording list reliably for the bundle itself, less so for its runtime child.
/// If macOS does not grant the permission immediately (common after the first
/// prompt or after a reinstall), also open the matching System Settings pane so
/// clicking "Grant access" always gives immediate visual feedback.
async fn request_permissions(driver: Option<&Path>, which: Option<&str>) -> Result<()> {
    let embedded = cua::embedded::active();
    let which = if embedded {
        let Some(missing) = missing_permission(fresh_grants().await, which) else {
            return Ok(());
        };
        missing
    } else {
        which
    };
    let mut asked_via_shell = false;
    if cfg!(target_os = "macos")
        && let Some(shell) = crate::web::http_shell::HttpShell::from_env()?
        && shell
            .call("request_permissions", json!({ "permission": which }))
            .await
            .is_ok()
    {
        asked_via_shell = true;
    }
    if !asked_via_shell {
        if let Some(driver) = driver.filter(|_| !embedded) {
            cua::request_permissions(driver).await?;
        } else {
            cua::embedded::request_permission(which);
        }
    }
    if cfg!(target_os = "macos") {
        if let Some(missing) = missing_permission(fresh_grants().await, which) {
            let _ = open(privacy_settings_url(missing)).await;
        }
    }
    Ok(())
}
/// Forget this app's TCC records; only its own bundle identifier is touched.
async fn reset_permissions(which: Option<&str>) -> Result<()> {
    ensure!(
        cua::embedded::active(),
        "Only the Cranibox app on macOS can reset its permissions."
    );
    let Some(which) = missing_permission(fresh_grants().await, which) else {
        return Ok(());
    };
    let services: &[&str] = match which {
        Some("screen_recording") => &["ScreenCapture"],
        Some("accessibility") => &["Accessibility"],
        _ => &["ScreenCapture", "Accessibility"],
    };
    for service in services {
        let status = Command::new("/usr/bin/tccutil")
            .args(["reset", service, cua::embedded::HOST_BUNDLE_ID])
            .stdin(Stdio::null())
            .stdout(Stdio::null())
            .stderr(Stdio::null())
            .status()
            .await
            .context("run tccutil")?;
        ensure!(status.success(), "tccutil could not reset {service}");
    }
    Ok(())
}
fn driver() -> Result<PathBuf, AppError> {
    cua::locate().ok_or_else(|| conflict("Install cua-driver first."))
}
/// Share (or stop sharing) a desktop server; a probe must succeed before sharing.
fn share_desktop(path: &Path, desktop: Option<Desktop>) -> Result<()> {
    if let Some(desktop) = &desktop {
        desktop.validate()?;
    }
    Config::update(path, |c| {
        if c.desktop != desktop {
            c.desktop = desktop;
            c.desktop_epoch = c
                .desktop_epoch
                .checked_add(1)
                .context("desktop generation exhausted")?;
        }
        Ok(())
    })?;
    Ok(())
}
/// Open a System Settings deep link (macOS only).
async fn open(url: &str) -> Result<()> {
    ensure!(
        cfg!(target_os = "macos"),
        "Open your system settings to change this."
    );
    let status = Command::new("/usr/bin/open")
        .arg(url)
        .stdin(Stdio::null())
        .stdout(Stdio::null())
        .stderr(Stdio::null())
        .status()
        .await?;
    ensure!(status.success(), "System Settings could not be opened");
    Ok(())
}

#[cfg(all(test, unix))]
mod tests {
    use super::*;
    use std::sync::Arc;

    struct Fake {
        path: PathBuf,
        browser: manager::Service,
    }
    #[async_trait::async_trait]
    impl Host for Fake {
        fn config_path(&self) -> &Path {
            &self.path
        }
        async fn desktop(&self, command: desktop_service::Command) -> Result<Value> {
            Ok(match command {
                desktop_service::Command::Discover {} => json!({"services":[]}),
                _ => {
                    json!({"provider":"tailremote","installed":true,"running":false,"enabled":false,
                    "supported":true,"error":null})
                }
            })
        }
        async fn browser(&self, command: manager::Command) -> Result<Value> {
            self.browser.manage(command).await
        }
        async fn peers(&self, command: peers::Command) -> Result<Value> {
            peers::Store::new(self.path.clone()).manage(command).await
        }
    }

    #[test]
    fn only_denied_grants_are_requested() {
        let grants = (Some(true), Some(false));
        let states = macos_permissions(grants, (Some(false), Some(true)));
        assert_eq!(states[0].state, PermissionState::RestartRequired);
        assert_eq!(states[1].state, PermissionState::Denied);
        assert_eq!(
            missing_permission(grants, None),
            Some(Some("accessibility"))
        );
        assert_eq!(missing_permission(grants, Some("screen_recording")), None);
        assert_eq!(missing_permission((None, Some(true)), None), None);
        assert_eq!(
            missing_permission((Some(false), Some(false)), None),
            Some(None)
        );
        let states = macos_permissions((None, Some(true)), grants);
        assert_eq!(states[0].state, PermissionState::Unknown);
        assert_eq!(states[1].state, PermissionState::RestartRequired);
        assert_eq!(
            macos_permissions(grants, grants)[0].state,
            PermissionState::Granted
        );
    }

    #[tokio::test]
    async fn capabilities_follow_the_app_contract() {
        let root = tempfile::tempdir().unwrap();
        let path = root.path().join("peers.json");
        Config::update(&path, |_| Ok(())).unwrap();
        let (_stop, stopped) = tokio::sync::oneshot::channel::<()>();
        let host = Fake {
            browser: manager::Service::start_with(
                path.clone(),
                async move {
                    let _ = stopped.await;
                },
                Arc::new(Vec::new),
            ),
            path: path.clone(),
        };
        let service = Service::new(&path);
        let list = service.list(&host).await.unwrap();
        let value = serde_json::to_value(&list).unwrap();
        // The exact JSON shape the UI builds against.
        assert!(matches!(
            value["platform"].as_str(),
            Some("linux" | "macos")
        ));
        let ids: Vec<_> = value["items"]
            .as_array()
            .unwrap()
            .iter()
            .map(|i| i["id"].as_str().unwrap())
            .collect();
        assert_eq!(ids, ["terminal", "desktop", "computer", "browser"]);
        for item in value["items"].as_array().unwrap() {
            let keys: Vec<_> = item.as_object().unwrap().keys().cloned().collect();
            assert_eq!(
                keys,
                [
                    "actions",
                    "error",
                    "id",
                    "permissions",
                    "provider",
                    "sharing"
                ]
            );
            let provider: Vec<_> = item["provider"]
                .as_object()
                .unwrap()
                .keys()
                .cloned()
                .collect();
            assert_eq!(
                provider,
                ["detail", "installed", "kind", "running", "version"]
            );
            assert!(item["sharing"]["enabled"].is_boolean());
            assert!(
                item["actions"]
                    .as_array()
                    .unwrap()
                    .contains(&json!("refresh"))
            );
            if cfg!(target_os = "macos") && item["id"] == "desktop" {
                let perm_ids: Vec<_> = item["permissions"]
                    .as_array()
                    .unwrap()
                    .iter()
                    .map(|p| p["id"].as_str().unwrap())
                    .collect();
                assert_eq!(perm_ids, ["screen_recording", "accessibility"]);
                assert!(
                    item["actions"]
                        .as_array()
                        .unwrap()
                        .contains(&json!("request_permissions"))
                );
                assert!(
                    item["actions"]
                        .as_array()
                        .unwrap()
                        .contains(&json!("open_settings"))
                );
            }
        }
        let browser = &value["items"][3];
        assert_eq!(browser["provider"]["installed"], false);
        // `use_profile` depends on the everyday browser profiles of whoever runs this.
        let actions: Vec<_> = browser["actions"]
            .as_array()
            .unwrap()
            .iter()
            .filter(|a| *a != "use_profile")
            .collect();
        assert_eq!(actions, [&json!("refresh")]);
        // Actions that do not apply now are refused before anything runs.
        let refused = service
            .act(
                &host,
                CapabilityId::Browser,
                CapabilityAction::Start,
                Value::Null,
            )
            .await
            .unwrap_err();
        assert_eq!(refused.status, 409);
        let item = service
            .act(
                &host,
                CapabilityId::Terminal,
                CapabilityAction::Refresh,
                Value::Null,
            )
            .await
            .unwrap();
        assert_eq!(item["id"], "terminal");
        // An externally configured browser can be unshared from here.
        host.peers(peers::Command::BrowserSharing {
            browser: Some(peers::browser::Provider::at(
                "127.0.0.1:9222".parse().unwrap(),
            )),
        })
        .await
        .unwrap();
        let item = service
            .act(
                &host,
                CapabilityId::Browser,
                CapabilityAction::Disable,
                Value::Null,
            )
            .await
            .unwrap();
        assert_eq!(item["sharing"], json!({"enabled":false,"address":null}));
        assert!(Config::read(&path).unwrap().browser.is_none());
    }

    #[tokio::test]
    async fn install_plans_run_once_and_expire() {
        let root = tempfile::tempdir().unwrap();
        let peers = root.path().join("peers.json");
        let mut setup = Setup::new(&peers);
        let plan = setup.review().unwrap();
        assert_eq!(plan.url.as_deref(), Some(cua::INSTALL_URL));
        assert_eq!(
            plan.commands,
            [format!(
                "/bin/bash -c \"$(curl -fsSL {})\"",
                cua::INSTALL_URL
            )]
        );
        assert!(plan.expires_at > now() && plan.expires_at <= now() + 600);
        // A wrong id consumes the plan; nothing starts.
        assert!(setup.begin("wrong", |_| unreachable!()).is_err());
        assert!(setup.begin(&plan.plan_id, |_| unreachable!()).is_err());
        let plan = setup.review().unwrap();
        let ran = Arc::new(std::sync::Mutex::new(vec![]));
        let seen = ran.clone();
        setup
            .begin(&plan.plan_id, move |command| {
                seen.lock().unwrap().push(command);
                tokio::spawn(async { anyhow::bail!("fixture failure") })
            })
            .unwrap();
        assert_eq!(*ran.lock().unwrap(), plan.commands);
        assert_eq!(
            std::fs::read_to_string(peers.with_file_name("cua-setup.json")).unwrap(),
            r#"{"phase":"running","error":null}"#
        );
        assert!(setup.begin(&plan.plan_id, |_| unreachable!()).is_err());
        while setup.running() {
            tokio::time::sleep(Duration::from_millis(10)).await;
            setup.reconcile().await;
        }
        assert_eq!(setup.record.phase, Phase::Failed);
        // A restart during installation is reported, never replayed.
        std::fs::write(
            peers.with_file_name("cua-setup.json"),
            r#"{"phase":"running","error":null}"#,
        )
        .unwrap();
        let restarted = Setup::new(&peers);
        assert_eq!(restarted.record.phase, Phase::Interrupted);
        assert!(!restarted.running() && restarted.plan.is_none());
        // An expired plan is refused.
        let mut setup = Setup::new(&peers);
        let plan = setup.review().unwrap();
        setup.plan.as_mut().unwrap().created = Instant::now() - PLAN_TTL;
        assert!(setup.begin(&plan.plan_id, |_| unreachable!()).is_err());
    }
}
