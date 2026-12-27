//! Compare two already verified exports across the owner channel without activating either.
use agent_workspace_runtime::{client::Fleet, protocol::valid_node_id};
use anyhow::{Context, Result, ensure};
use base64::{Engine as _, engine::general_purpose::STANDARD};
use std::{fs::File, io::Read};
#[tokio::main]
async fn main() -> Result<()> {
    let mut args = std::env::args().skip(1);
    let node = args.next().context("source node id")?;
    let platform = args.next().context("platform")?;
    let version = args.next().context("version")?;
    ensure!(
        valid_node_id(&node)
            && matches!(
                platform.as_str(),
                "darwin-arm64" | "win32-x64" | "linux-x64-gnu"
            ),
        "Invalid source or platform"
    );
    cranibox_node::update::version::Version::parse(&version)?;
    let path = cranibox_node::settings::default_path();
    let local = cranibox_node::update::runtime_root(path.parent().unwrap())
        .join("exports")
        .join(&platform)
        .join(&version);
    let fleet = Fleet::new(path.with_file_name("peers.json"));
    for kind in ["runtime", "desktop"] {
        let mut f = File::open(local.join(format!("{kind}.tgz")))?;
        let mut remaining = f.metadata()?.len();
        let total = remaining;
        let mut i = 0;
        while remaining > 0 {
            let path =
                format!("/api/v1/nodes/{node}/update/packages/{platform}/{version}/{kind}/{i}");
            let data = fleet.get(&node, &path).await?;
            let bytes = STANDARD.decode(data["data"].as_str().context("missing data")?)?;
            ensure!(
                !bytes.is_empty() && bytes.len() as u64 <= remaining,
                "Invalid chunk length"
            );
            let mut expected = vec![0; bytes.len()];
            f.read_exact(&mut expected)?;
            ensure!(expected == bytes, "Mismatched {kind} chunk {i}");
            remaining -= bytes.len() as u64;
            i += 1;
        }
        println!("{kind} matched {total} bytes across {i} chunks");
    }
    Ok(())
}
