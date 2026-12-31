//! The desktop owns the launcher; the versioned child owns the node and interface.
use crate::AppState;
use anyhow::{Context, Result};
use cranibox_node::{
    update::{
        launcher::{self, LauncherConfig},
        layout::Layout,
    },
    web::{endpoint, http_shell::LocalInterface, standalone::Shell},
};
use serde_json::Value;
use std::{
    path::{Path, PathBuf},
    sync::Arc,
    time::{Duration, Instant},
};
use tauri::Manager;

pub fn adopted(root: &Path) -> Result<bool> {
    Ok(Layout::new(root).pointer()?.is_some())
}

pub async fn start(
    app: tauri::AppHandle,
    state: Arc<AppState>,
    settings: PathBuf,
    root: PathBuf,
    shell: Arc<dyn Shell>,
) -> Result<()> {
    let mut task = state.managed_task.lock().await;
    if state.stop.is_cancelled() {
        return Ok(());
    }
    let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await?;
    let token = agent_workspace_runtime::config::token();
    let mut config = LauncherConfig::new(
        root,
        vec!["--config".into(), settings.as_os_str().to_owned()],
    );
    config.env = vec![
        (
            "CRANIBOX_SHELL_EXE".into(),
            std::env::current_exe()?.into_os_string(),
        ),
        (
            "CRANIBOX_SHELL_URL".into(),
            format!("http://{}", listener.local_addr()?).into(),
        ),
        ("CRANIBOX_SHELL_TOKEN".into(), token.clone().into()),
        ("CRANIBOX_SHELL_VERSION".into(), crate::VERSION.into()),
        (
            "CRANIBOX_SHELL_API".into(),
            cranibox_node::update::desktop::SHELL_API.to_string().into(),
        ),
    ];
    #[cfg(unix)]
    {
        let mut terminate =
            tokio::signal::unix::signal(tokio::signal::unix::SignalKind::terminate())?;
        let app = app.clone();
        let state = state.clone();
        tokio::spawn(async move {
            tokio::select! {
                _ = state.stop.cancelled() => return,
                _ = terminate.recv() => {},
                _ = tokio::signal::ctrl_c() => {},
            }
            crate::quit_app(app, state).await;
        });
    }
    let peers = cranibox_node::peer::config::path_for(&settings);
    let stop = state.stop.child_token();
    let mut server = tokio::spawn(cranibox_node_desktop::shell_server::serve(
        listener,
        token,
        shell,
        stop.clone(),
    ));
    cranibox_node::update::start_terminal_host(peers.parent().unwrap_or(&peers)).await;
    let mut launcher = tokio::spawn(launcher::run(config, stop.clone()));
    let running = state.clone();
    *task = Some(tokio::spawn(async move {
        let mut monitor = InterfaceMonitor::new();
        let result = loop {
            tokio::select! {
                result = &mut launcher => break match result {
                    Ok(Ok(code)) => format!("Runtime launcher exited ({code})"),
                    Ok(Err(error)) => format!("Runtime launcher: {error:#}"),
                    Err(error) => format!("Runtime launcher task: {error}"),
                },
                result = &mut server => {
                    stop.cancel();
                    let _ = launcher.await;
                    break format!("Shell server stopped: {result:?}");
                }
                refreshed = monitor.next(&app, &running, &peers) => {
                    if let Err(error) = refreshed {
                        let mut service = running.service.lock().await;
                        service.url = None;
                        service.interface = None;
                        service.error = Some(format!("Waiting for runtime interface: {error:#}"));
                    }
                }
            }
        };
        stop.cancel();
        server.abort();
        let mut service = running.service.lock().await;
        service.url = None;
        service.interface = None;
        if !running.stop.is_cancelled() {
            service.error = Some(result);
        }
    }));
    Ok(())
}

/// Attach the user-session tray and window to an already running Windows `CraniBox`
/// system service instead of spawning a duplicate node process.
#[cfg(windows)]
pub async fn attach_service(
    app: tauri::AppHandle,
    state: Arc<AppState>,
    settings: PathBuf,
    shell: Arc<dyn Shell>,
) -> Result<()> {
    let mut task = state.managed_task.lock().await;
    if state.stop.is_cancelled() {
        return Ok(());
    }
    let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await?;
    let shell_url = format!("http://{}", listener.local_addr()?);
    let shell_token = agent_workspace_runtime::config::token();
    let peers = cranibox_node::peer::config::path_for(&settings);
    let stop = state.stop.child_token();
    let mut server = tokio::spawn(cranibox_node_desktop::shell_server::serve(
        listener,
        shell_token.clone(),
        shell,
        stop.clone(),
    ));
    let running = state.clone();
    *task = Some(tokio::spawn(async move {
        let mut attached_url: Option<String> = None;
        let mut monitor = InterfaceMonitor::new();
        loop {
            tokio::select! {
                _ = stop.cancelled() => break,
                _ = &mut server => break,
                refreshed = monitor.next(&app, &running, &peers) => {
                    match refreshed {
                        Ok(()) => {
                            let (cur_url, cur_iface) = {
                                let service = running.service.lock().await;
                                (service.url.clone(), service.interface.clone())
                            };
                            if cur_url != attached_url
                                && let Some(iface) = cur_iface
                            {
                                let _ = iface
                                    .request(
                                        "POST",
                                        "/api/shell",
                                        serde_json::json!({
                                            "operation": "attach_user_shell",
                                            "url": shell_url,
                                            "token": shell_token,
                                        }),
                                    )
                                    .await;
                                attached_url = cur_url;
                            }
                        }
                        Err(error) => {
                            attached_url = None;
                            let mut service = running.service.lock().await;
                            service.url = None;
                            service.interface = None;
                            service.error = Some(format!("Waiting for CraniBox Windows Service: {error:#}"));
                        }
                    }
                }
            }
        }
        if let Some(iface) = running.service.lock().await.interface.clone() {
            let _ = iface
                .request(
                    "POST",
                    "/api/shell",
                    serde_json::json!({
                        "operation": "detach_user_shell",
                        "token": shell_token,
                    }),
                )
                .await;
        }
        stop.cancel();
        server.abort();
        let mut service = running.service.lock().await;
        service.url = None;
        service.interface = None;
    }));
    Ok(())
}

struct InterfaceMonitor {
    endpoint: endpoint::Monitor,
    delay: Duration,
    started: Instant,
}

impl InterfaceMonitor {
    fn new() -> Self {
        Self {
            endpoint: endpoint::Monitor::default(),
            delay: Duration::ZERO,
            started: Instant::now(),
        }
    }

    async fn next(&mut self, app: &tauri::AppHandle, state: &AppState, peers: &Path) -> Result<()> {
        if !self.delay.is_zero() {
            tokio::time::sleep(self.delay).await;
        }
        // The tray invalidates the interface on a failed health request, even
        // when the runtime has not yet replaced its endpoint registration.
        let connected = {
            let service = state.service.lock().await;
            service.interface.is_some() && service.url.is_some()
        };
        let result = match self.endpoint.poll(peers, connected).await {
            Ok(Some(url)) => refresh(app, state, url).await,
            Ok(None) => Ok(()),
            Err(error) => Err(error),
        };
        self.schedule(connected, result)
    }

    fn schedule(&mut self, connected: bool, result: Result<()>) -> Result<()> {
        self.delay = if result.is_ok() {
            Duration::from_secs(1)
        } else if connected || self.delay.is_zero() {
            Duration::from_millis(100)
        } else {
            (self.delay * 2).min(Duration::from_secs(1))
        };
        // Keep the original startup grace period: a missing first registration
        // must not flash a failure on the splash page or open a background window.
        if !connected && self.started.elapsed() < Duration::from_secs(1) {
            return Ok(());
        }
        result
    }
}

async fn refresh(app: &tauri::AppHandle, state: &AppState, url: String) -> Result<()> {
    {
        let service = state.service.lock().await;
        if service.url.as_ref() == Some(&url) && service.interface.is_some() {
            return Ok(());
        }
    }
    let interface = Arc::new(LocalInterface::connect(&url).await?);
    if state.stop.is_cancelled() {
        return Ok(());
    }
    if let Some(window) = app.get_webview_window("main") {
        window.navigate(url.parse()?)?;
    }
    if let Some(window) = app.get_webview_window("terminal") {
        let mut terminal: url::Url = url.parse()?;
        terminal.query_pairs_mut().append_pair("window", "terminal");
        window.navigate(terminal)?;
    }
    let mut service = state.service.lock().await;
    service.url = Some(url);
    service.interface = Some(interface);
    service.error = None;
    Ok(())
}

/// Keep native decisions on the same App API as browser decisions.
pub async fn dispatch(state: &AppState, method: &str, path: &str, body: Value) -> Result<Value> {
    let (managed, interface, local) = {
        let service = state.service.lock().await;
        (
            service.managed,
            service.interface.clone(),
            service.local.clone(),
        )
    };
    if managed {
        let interface = interface.context("Runtime interface unavailable")?;
        interface
            .request(method, &format!("/api/v1/app{path}"), body)
            .await
    } else {
        cranibox_node::app::dispatch(local, method, path, body)
            .await
            .map_err(|error| anyhow::anyhow!("{}", error.message))
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use cranibox_node::update::{npm::executable_relative_path, version::Version};

    #[test]
    fn probe_immediately_then_back_off_without_reporting_startup_as_failure() {
        let mut monitor = InterfaceMonitor::new();
        assert!(monitor.delay.is_zero());
        let failed = || Err(anyhow::anyhow!("not registered"));
        assert!(monitor.schedule(false, failed()).is_ok());
        assert_eq!(monitor.delay, Duration::from_millis(100));
        monitor.started -= Duration::from_secs(1);
        for millis in [200, 400, 800, 1000, 1000] {
            assert!(monitor.schedule(false, failed()).is_err());
            assert_eq!(monitor.delay, Duration::from_millis(millis));
        }
        monitor.schedule(false, Ok(())).unwrap();
        assert_eq!(monitor.delay, Duration::from_secs(1));
        assert!(monitor.schedule(true, failed()).is_err());
        assert_eq!(monitor.delay, Duration::from_millis(100));
    }

    #[test]
    fn adoption_requires_a_valid_pointer() {
        let root = std::env::temp_dir().join(format!(
            "desktop-adoption-{}",
            agent_workspace_runtime::config::token()
        ));
        assert!(!adopted(&root).unwrap());
        assert!(!root.exists(), "Detection must not create a runtime");
        let layout = Layout::new(&root);
        let version = Version::parse("1.0.0").unwrap();
        let stage = layout.begin_stage(&version).unwrap();
        let executable = stage.join(executable_relative_path());
        std::fs::create_dir_all(executable.parent().unwrap()).unwrap();
        std::fs::write(executable, b"test").unwrap();
        layout.commit_stage(&version).unwrap();
        assert!(!adopted(&root).unwrap());
        layout.activate(&version).unwrap();
        assert!(adopted(&root).unwrap());
        std::fs::write(root.join("current.json"), b"invalid").unwrap();
        assert!(
            adopted(&root).is_err(),
            "Corrupt pointers must not fall back to an embedded node"
        );
        std::fs::remove_dir_all(root).unwrap();
    }
}
