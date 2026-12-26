//! One program per device: `cranibox` runs this device's node and its web interface.
use anyhow::Result;

/// The published version: CI stamps dev builds (`<Cargo version>-dev.<run>`) through
/// `CRANIBOX_BUILD_VERSION`; local builds report the Cargo version.
const VERSION: &str = match option_env!("CRANIBOX_BUILD_VERSION") {
    Some(version) if !version.is_empty() => version,
    _ => env!("CARGO_PKG_VERSION"),
};

#[tokio::main(worker_threads = 2)]
async fn main() -> Result<()> {
    let args: Vec<String> = std::env::args().collect();
    if agent_workspace_runtime::peers::tasks::worker::maybe_serve(&args).await? {
        return Ok(());
    }
    // `serve --daemon|status|stop`: before the managed launcher, which would otherwise
    // run the service in the foreground.
    if let Some(code) = cranibox_node::daemon::intercept(&args) {
        std::process::exit(code);
    }
    #[cfg(feature = "managed")]
    {
        cranibox_node::update::set_product_version(VERSION);
        // Android executes the APK-extracted native library. Its writable app
        // directories cannot contain executable code, so the desktop launcher's
        // adopted runtime copy cannot run there. Updates arrive through the APK.
        #[cfg(not(target_os = "android"))]
        if let Some(code) = cranibox_node::update::cli::auto_launch(&args).await? {
            std::process::exit(code);
        }
    }
    cranibox_node::cli::run_program(args, VERSION).await
}
