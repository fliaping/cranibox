//! Per-pair file sharing, independent of the legacy absolute-path exec API.
use agent_workspace_runtime::{
    client::Fleet, config, peers::config::Config, protocol::valid_node_id,
};
use anyhow::{Context, Result, bail, ensure};
use base64::{Engine as _, engine::general_purpose::STANDARD};
use cap_std::fs::{Dir, OpenOptions};
use cranibox_contracts::app::AppError;
use serde::{Deserialize, Serialize};
use serde_json::{Value, json};
use sha2::{Digest, Sha256};
use std::{
    io::{ErrorKind, Read, Seek, SeekFrom, Write},
    path::{Path, PathBuf},
};
const BLOCK: usize = 512 * 1024;
const MAX_SIZE: u64 = 4 << 30;
#[derive(Default, Clone, Copy, Serialize, Deserialize)]
#[serde(default, deny_unknown_fields)]
struct Rights {
    receive: bool,
    read: bool,
    write: bool,
    manage: bool,
}
#[derive(Serialize, Deserialize)]
struct Policy {
    binding: String,
    rights: Rights,
}
fn folder(_peers: &Path, peer: &str) -> Result<PathBuf> {
    #[cfg(test)]
    let home = _peers.parent().unwrap().to_owned();
    #[cfg(not(test))]
    let home = std::env::home_dir().context("Home unavailable")?;
    Ok(home
        .join("Downloads")
        .join("CraniBox")
        .join(format!("peer-{peer}")))
}
fn root(path: &Path) -> Result<Dir> {
    let base = path
        .parent()
        .and_then(Path::parent)
        .context("Missing Downloads")?;
    std::fs::create_dir_all(base)?;
    let mut dir = Dir::open_ambient_dir(base, cap_std::ambient_authority())?;
    for name in [std::ffi::OsStr::new("CraniBox"), path.file_name().unwrap()] {
        if let Err(e) = dir.create_dir(name)
            && e.kind() != ErrorKind::AlreadyExists
        {
            return Err(e.into());
        }
        ensure!(
            dir.symlink_metadata(name)?.is_dir(),
            "Unsafe sharing directory"
        );
        dir = dir.open_dir(name)?;
    }
    Ok(dir)
}
fn policy(peers: &Path, peer: &str, cred: Option<&str>, save: Option<Rights>) -> Result<Rights> {
    ensure!(valid_node_id(peer), "Invalid device");
    let cfg = Config::read(peers)?;
    let g = cfg
        .grants
        .get(peer)
        .context("No incoming pairing for this device")?;
    let key = g
        .peer
        .as_ref()
        .filter(|p| p.verified)
        .context("Verify the pairing first")?;
    ensure!(
        cred.is_none_or(|v| config::matches(v, &g.credential)),
        "Pairing changed"
    );
    let binding = format!(
        "{:x}",
        Sha256::digest(format!(
            "{}:{}:{}",
            cfg.node_id,
            g.credential,
            key.identity.fingerprint()
        ))
    );
    let path = peers.with_file_name(format!("share-{peer}.json"));
    if let Some(rights) = save {
        ensure!(cred.is_none(), "Local settings only");
        if rights.receive || rights.read || rights.write || rights.manage {
            let dir = root(&folder(peers, peer)?)?;
            if rights.receive {
                dir.create_dir_all("Inbox")?;
            }
        }
        config::write_private(
            &path,
            &serde_json::to_vec(&Policy { binding, rights })?,
            true,
        )?;
        return Ok(rights);
    }
    let Ok(bytes) = config::read_bounded(path, 4096) else {
        return Ok(Rights::default());
    };
    let p: Policy = serde_json::from_slice(&bytes)?;
    Ok(if p.binding == binding {
        p.rights
    } else {
        Rights::default()
    })
}
pub(crate) async fn route(peers: &Path, body: Value) -> Result<Value, AppError> {
    use crate::app::{error, remote_error};
    if body["action"] == "history" {
        return Ok(json!({"entries":history(peers)}));
    }
    let node = body["node"]
        .as_str()
        .filter(|n| valid_node_id(n))
        .ok_or_else(|| error(400, "invalid", "Invalid device"))?
        .to_owned();
    if matches!(body["action"].as_str(), Some("policy" | "save")) {
        let peers = peers.to_owned();
        return tokio::task::spawn_blocking(move || -> Result<Value> {
            let save = if body["action"] == "save" {
                Some(serde_json::from_value(body["rights"].clone())?)
            } else {
                None
            };
            let _lock = config::lock_credentials(&peers.with_file_name("file-sharing"))?;
            let rights = policy(&peers, &node, None, save)?;
            Ok(json!({"rights":rights,"folder":folder(&peers,&node)?}))
        })
        .await
        .map_err(|_| error(503, "busy", "Sharing unavailable"))?
        .map_err(|e| error(409, "sharing", e.to_string()));
    }
    let cfg = Config::read(peers).map_err(remote_error)?;
    if !cfg
        .routes
        .get(&node)
        .and_then(|r| r.target_identity.as_ref())
        .is_some_and(|p| p.verified)
    {
        return Err(error(
            403,
            "pairing",
            "A verified outbound pairing is required",
        ));
    }
    Fleet::new(peers.to_owned())
        .post(&node, &format!("/api/v1/nodes/{node}/exchange"), body)
        .await
        .map_err(remote_error)
}
#[derive(Deserialize, Default)]
#[serde(default, deny_unknown_fields)]
pub(crate) struct Request {
    node: String,
    action: String,
    path: String,
    to: String,
    size: u64,
    offset: u64,
    sha256: String,
    data: String,
    replace: bool,
}
pub(crate) fn serve(peers: &Path, peer: &str, cred: &str, r: Request) -> Result<Value> {
    let _lock = config::lock_credentials(&peers.with_file_name("file-sharing"))?;
    let rights = policy(peers, peer, Some(cred), None)?;
    ensure!(Config::read(peers)?.node_id == r.node, "Target mismatch");
    if r.action == "info" {
        return Ok(json!({"rights":rights,"version":1}));
    }
    ensure!(
        rights.read || rights.receive || rights.write || rights.manage,
        "File sharing disabled"
    );
    let result = exchange(&root(&folder(peers, peer)?)?, rights, &r)?;
    if result["done"] == true
        || result["eof"] == true
        || matches!(r.action.as_str(), "remove" | "move" | "mkdir")
    {
        let mut rows = history(peers);
        rows.insert(0,json!({"peer":peer,"action":r.action,"path":r.path,"time":crate::access::now(),"size":result["size"].as_u64().unwrap_or(r.size)}));
        rows.truncate(50);
        if config::write_private(
            &peers.with_file_name("transfer-history.json"),
            &serde_json::to_vec(&rows)?,
            true,
        )
        .is_err()
        {
            eprintln!("Could not record file transfer");
        }
    }
    Ok(result)
}
fn history(peers: &Path) -> Vec<Value> {
    config::read_bounded(peers.with_file_name("transfer-history.json"), 1024 * 1024)
        .ok()
        .and_then(|b| serde_json::from_slice(&b).ok())
        .unwrap_or_default()
}
fn component(name: &str) -> bool {
    let stem = name
        .split('.')
        .next()
        .unwrap_or_default()
        .trim_end()
        .to_ascii_uppercase();
    !name.is_empty()
        && name.len() <= 240
        && !name.starts_with('.')
        && !name.ends_with([' ', '.'])
        && !name
            .chars()
            .any(|c| c.is_control() || "/\\:*?\"<>|".contains(c))
        && !matches!(
            stem.as_str(),
            "CON" | "PRN" | "AUX" | "NUL" | "CONIN$" | "CONOUT$"
        )
        && !["COM", "LPT"].iter().any(|p| {
            stem.strip_prefix(p)
                .is_some_and(|v| v.chars().count() == 1 && v.chars().all(char::is_numeric))
        })
}
fn safe(root: &Dir, path: &str) -> Result<()> {
    ensure!(
        path.len() <= 2048 && path.split('/').count() <= 48,
        "Path too long"
    );
    let mut prefix = PathBuf::new();
    for name in path.split('/') {
        ensure!(component(name), "Invalid file name");
        prefix.push(name);
        match root.symlink_metadata(&prefix) {
            Ok(m) => ensure!(
                m.is_dir() || m.is_file(),
                "Links and special files are not shared"
            ),
            Err(e) if e.kind() == ErrorKind::NotFound => {}
            Err(e) => return Err(e.into()),
        }
    }
    Ok(())
}
fn hash(root: &Dir, path: &str) -> Result<String> {
    let mut digest = Sha256::new();
    std::io::copy(&mut root.open(path)?.take(MAX_SIZE + 1), &mut digest)?;
    Ok(format!("{:x}", digest.finalize()))
}
fn exchange(root: &Dir, rights: Rights, r: &Request) -> Result<Value> {
    let path = r.path.as_str();
    if r.action != "list" || !path.is_empty() {
        safe(root, path)?
    }
    match r.action.as_str() {
        "list" => {
            ensure!(rights.read, "Read permission required");
            let mut rows = Vec::new();
            for entry in root.read_dir(if path.is_empty() { "." } else { path })? {
                let entry = entry?;
                let Ok(name) = entry.file_name().into_string() else {
                    continue;
                };
                if !component(&name) {
                    continue;
                }
                let m = entry.metadata()?;
                if !m.is_file() && !m.is_dir() {
                    continue;
                }
                rows.push(
                    json!({"name":name,"folder":m.is_dir(),"size":if m.is_file(){m.len()}else{0}}),
                );
                ensure!(rows.len() <= 2000, "Too many entries in one folder");
            }
            Ok(json!({"entries":rows}))
        }
        "read" => {
            ensure!(rights.read, "Read permission required");
            ensure!(root.symlink_metadata(path)?.is_file(), "Not a regular file");
            let mut file = root.open(path)?;
            let size = file.metadata()?.len();
            ensure!(
                r.offset <= size && size <= MAX_SIZE,
                "Invalid offset or file larger than 4 GiB"
            );
            file.seek(SeekFrom::Start(r.offset))?;
            let mut buf = vec![0; BLOCK.min((size - r.offset) as usize)];
            file.read_exact(&mut buf)?;
            let eof = r.offset + buf.len() as u64 == size;
            let sha = if eof { Some(hash(root, path)?) } else { None };
            Ok(json!({"size":size,"data":STANDARD.encode(buf),"sha256":sha,"eof":eof}))
        }
        "mkdir" => {
            ensure!(rights.write, "Write permission required");
            root.create_dir(path)?;
            Ok(json!({}))
        }
        "move" => {
            ensure!(rights.manage, "Manage permission required");
            safe(root, &r.to)?;
            ensure!(!root.try_exists(&r.to)?, "Destination already exists");
            root.rename(path, root, &r.to)?;
            Ok(json!({}))
        }
        "remove" => {
            ensure!(rights.manage, "Manage permission required");
            if root.symlink_metadata(path)?.is_dir() {
                root.remove_dir(path)?
            } else {
                root.remove_file(path)?
            }
            Ok(json!({}))
        }
        "begin" | "chunk" | "cancel" => upload(root, rights, r),
        _ => bail!("Unknown transfer action"),
    }
}
fn upload(root: &Dir, rights: Rights, r: &Request) -> Result<Value> {
    let path = r.path.as_str();
    ensure!(
        rights.write || (rights.receive && path.starts_with("Inbox/") && !r.replace),
        "Receive or write permission required"
    );
    ensure!(
        r.size <= MAX_SIZE
            && r.sha256.len() == 64
            && r.sha256.bytes().all(|c| c.is_ascii_hexdigit()),
        "Invalid size or SHA-256"
    );
    let part = format!(
        ".{:x}.partial",
        Sha256::digest(format!("{}:{}:{}", r.size, r.sha256, path))
    );
    let existing = match root.symlink_metadata(&part) {
        Ok(m) => {
            ensure!(m.is_file(), "Invalid partial file");
            Some(m.len())
        }
        Err(e) if e.kind() == ErrorKind::NotFound => None,
        Err(e) => return Err(e.into()),
    };
    if r.action == "cancel" {
        if existing.is_some() {
            root.remove_file(part)?;
        }
        return Ok(json!({}));
    }
    ensure!(r.replace || !root.try_exists(path)?, "File already exists");
    if r.action == "begin" {
        return Ok(json!({"received":existing.unwrap_or(0)}));
    }
    let bytes = STANDARD.decode(&r.data)?;
    ensure!(
        bytes.len() <= BLOCK
            && r.offset == existing.unwrap_or(0)
            && r.offset <= r.size
            && bytes.len() as u64 <= r.size - r.offset,
        "Invalid transfer offset"
    );
    let end = r.offset + bytes.len() as u64;
    ensure!(!bytes.is_empty() || end == r.size, "Empty block");
    let mut opts = OpenOptions::new();
    opts.write(true).append(true).create_new(existing.is_none());
    let mut file = root.open_with(&part, &opts)?;
    ensure!(file.metadata()?.len() == r.offset, "Partial file changed");
    file.write_all(&bytes)?;
    if end == r.size {
        file.sync_all()?;
    }
    drop(file);
    if end == r.size {
        if hash(root, &part)? != r.sha256 {
            root.remove_file(part)?;
            bail!("SHA-256 mismatch")
        }
        if let Some((parent, _)) = path.rsplit_once('/') {
            root.create_dir_all(parent)?;
        }
        if r.replace {
            root.rename(&part, root, path)?;
        } else {
            // Publish without replacing a file just created by a local application.
            root.hard_link(&part, root, path)?;
            root.remove_file(&part)?;
        }
    }
    Ok(json!({"received":end,"done":end==r.size}))
}
#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn confines_paths_and_rejects_corruption() {
        let tmp = tempfile::tempdir().unwrap();
        let dir = root(&tmp.path().join("CraniBox/node")).unwrap();
        for path in [
            "../bad", "C:/temp", "a//b", "a/../b", "/x", "a\\b", "foo:bar", ".part", "LPT1.txt",
            "NUL", "foo.", "abc/ ",
        ] {
            assert!(safe(&dir, path).is_err(), "{path}");
        }
        #[cfg(unix)]
        {
            std::os::unix::fs::symlink(tmp.path(), tmp.path().join("CraniBox/node/link")).unwrap();
            assert!(safe(&dir, "link/x").is_err());
        }
        let rights = Rights {
            write: true,
            ..Default::default()
        };
        let r = Request {
            path: "abc".into(),
            action: "chunk".into(),
            sha256: "0".repeat(64),
            size: 2,
            data: STANDARD.encode(b"ab"),
            ..Default::default()
        };
        assert!(
            exchange(&dir, rights, &r)
                .unwrap_err()
                .to_string()
                .contains("mismatch")
        );
        assert!(!dir.exists("abc"));
    }
}
