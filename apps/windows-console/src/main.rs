//! This image deliberately has no generic CLI, web control panel or update commands.
#[cfg(windows)]
fn main() -> anyhow::Result<()> {
    use anyhow::{Context, ensure};
    use cranibox_desktop::tailremote::console as native;
    use cranibox_node::peer::console;
    use std::time::Duration;
    use tokio_util::sync::CancellationToken;
    let args: Vec<_> = std::env::args().skip(1).collect();
    let [role] = args.as_slice() else {
        anyhow::bail!("Use the local CraniBox console installer")
    };
    ensure!(
        cranibox_desktop::tailremote::compiled_in(),
        "Native host unavailable"
    );
    if role == "--service" {
        std::process::exit(native::service());
    }
    let exe = std::env::current_exe()?;
    let path = exe
        .parent()
        .context("Missing program directory")?
        .join("state")
        .join("peers.json");
    let runtime = tokio::runtime::Builder::new_multi_thread()
        .enable_all()
        .build()?;
    if role == "--pair" {
        return runtime.block_on(console::enrol(path));
    }
    ensure!(
        role == "--host" && native::start(),
        "Not an active SCM console host"
    );
    let stop = CancellationToken::new();
    runtime.block_on(async {
        let mut task = tokio::spawn(console::serve(path, stop.clone()));
        let mut tick = tokio::time::interval(Duration::from_millis(250));
        loop {
            tokio::select! {
                result = &mut task => return result?,
                _ = tick.tick() => if !native::poll() {break;}
            }
        }
        stop.cancel();
        task.await?
    })
}
#[cfg(not(windows))]
fn main() {
    eprintln!("CraniBox Console requires Windows");
}
