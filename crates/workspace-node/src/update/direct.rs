//! Signed release envelopes. Only an encrypted owner can fetch a bounded part of
//! an exported package. Neither endpoint takes a network URL or filesystem path.
use super::{
    manager::MAX_DOWNLOAD,
    npm::{self, Release},
    version::Version,
};
use agent_workspace_runtime::client::Fleet;
use anyhow::{Context, Result, ensure};
use base64::{Engine as _, engine::general_purpose::STANDARD};
use serde::{Deserialize, Serialize};
use serde_json::{Value, json};
use sha2::{Digest, Sha512};
use std::{
    fs,
    io::{Read, Seek, SeekFrom},
    path::{Path, PathBuf},
};
use tokio::io::AsyncWriteExt;

const CHUNK: u64 = 512 * 1024;
const FORMAT: &str = "cranibox-release-v1";
#[derive(Deserialize, Serialize, Clone)]
#[serde(deny_unknown_fields)]
pub(crate) struct Envelope {
    pub manifest: String,
    pub signature: String,
}
#[derive(Deserialize, Serialize, Clone)]
#[serde(deny_unknown_fields)]
struct Artifact {
    size: u64,
    sha512: String,
}
#[derive(Deserialize, Serialize)]
#[serde(deny_unknown_fields)]
struct Manifest {
    format: String,
    platform: String,
    version: String,
    runtime: Artifact,
    desktop: Option<Artifact>,
    #[serde(skip)]
    signer: String,
}

pub(crate) fn key_ids() -> Vec<String> {
    super::signing::peer_ids()
}

fn accepts(info: &Value, signer: &str) -> bool {
    info["direct_key"] == signer
        || info["direct_keys"]
            .as_array()
            .is_some_and(|keys| keys.iter().any(|id| id == signer))
}
// Keep the platform names in sync with scripts/release/direct.mjs.
fn supports_direct(platform: &str) -> bool {
    matches!(
        platform,
        "darwin-arm64"
            | "darwin-x64"
            | "win32-x64"
            | "linux-x64-gnu"
            | "linux-arm64-gnu"
            | "android-arm64"
    )
}

fn validate(platform: &str, version: &str) -> Result<()> {
    ensure!(supports_direct(platform), "Unsupported release platform");
    Version::parse(version)?;
    ensure!(
        !version.contains('+') && !version.to_ascii_lowercase().ends_with(".staging"),
        "Invalid release version"
    );
    Ok(())
}
impl Envelope {
    fn verify(&self, platform: &str, version: &str) -> Result<Manifest> {
        validate(platform, version)?;
        let signer = super::signing::peer_signer(self)?;
        let mut m: Manifest = serde_json::from_str(&self.manifest)?;
        m.signer = signer;
        ensure!(
            m.format == FORMAT && m.platform == platform && m.version == version,
            "Signed release does not match requested platform and version"
        );
        for a in std::iter::once(&m.runtime).chain(m.desktop.iter()) {
            ensure!(
                (1..=MAX_DOWNLOAD).contains(&a.size) && STANDARD.decode(&a.sha512)?.len() == 64,
                "Invalid signed artifact"
            );
        }
        Ok(m)
    }
}
fn regular(path: &Path) -> Result<u64> {
    let meta = fs::symlink_metadata(path)?;
    ensure!(meta.is_file(), "Expected a regular release file");
    Ok(meta.len())
}
fn exported(root: &Path, platform: &str, version: &str) -> Result<(Envelope, Manifest, PathBuf)> {
    validate(platform, version)?;
    let mut dir = root.to_owned();
    for name in ["exports", platform, version] {
        dir.push(name);
        ensure!(
            fs::symlink_metadata(&dir)?.is_dir(),
            "Invalid release directory"
        );
    }
    let path = dir.join("release.json");
    ensure!(regular(&path)? <= 3072, "Release manifest too large");
    let envelope: Envelope = serde_json::from_slice(&fs::read(path)?)?;
    let manifest = envelope.verify(platform, version)?;
    ensure!(
        regular(&dir.join("runtime.tgz"))? == manifest.runtime.size,
        "Missing or incomplete runtime"
    );
    if let Some(app) = &manifest.desktop {
        ensure!(
            regular(&dir.join("desktop.tgz"))? == app.size,
            "Missing or incomplete app"
        );
    }
    Ok((envelope, manifest, dir))
}
fn target(info: &Value) -> Result<&str> {
    let platform = info["direct_platform"]
        .as_str()
        .context("Unsupported target")?;
    validate(platform, "1.0.0")?;
    Ok(platform)
}
pub(crate) fn offer(root: &Path, info: &Value) -> Option<Value> {
    let platform = target(info).ok()?;
    let current = Version::parse(info["runtime"]["version"].as_str()?).ok()?;
    fs::read_dir(root.join("exports").join(platform))
        .ok()?
        .flatten()
        .filter_map(|entry| {
            let v = entry.file_name().into_string().ok()?;
            let ver = Version::parse(&v).ok()?;
            if ver <= current {
                return None;
            }
            let (_, m, _) = exported(root, platform, &v).ok()?;
            if !accepts(info, &m.signer) {
                return None;
            }
            let full = info["remote_full"] == true && m.desktop.is_some();
            let size = if platform == "android-arm64" {
                m.desktop.as_ref().map_or(m.runtime.size, |a| a.size)
            } else {
                m.runtime.size + if full { m.desktop.as_ref()?.size } else { 0 }
            };
            Some((ver, json!({"version":v,"full":full,"size":size})))
        })
        .max_by(|a, b| a.0.cmp(&b.0))
        .map(|(_, v)| v)
}
pub(crate) fn attach(root: &Path, info: &Value, body: &mut Value) -> Result<()> {
    let platform = target(info)?;
    let version = body["spec"].as_str().context("Exact version required")?;
    let (envelope, m, _) = exported(root, platform, version)?;
    ensure!(
        accepts(info, &m.signer),
        "Target does not trust this release signer"
    );
    ensure!(
        body["full"] != true || (info["remote_full"] == true && m.desktop.is_some()),
        "Full signed update unavailable"
    );
    body["release"] = json!(envelope);
    Ok(())
}
pub(crate) fn verify_export(root: &Path, platform: &str, version: &str) -> Result<Value> {
    let (_, m, dir) = exported(root, platform, version)?;
    for (name, artifact) in [
        ("runtime", Some(&m.runtime)),
        ("desktop", m.desktop.as_ref()),
    ] {
        let Some(artifact) = artifact else { continue };
        let mut file = fs::File::open(dir.join(format!("{name}.tgz")))?;
        let mut hash = Sha512::new();
        let size = std::io::copy(&mut file, &mut hash)?;
        ensure!(
            size == artifact.size && STANDARD.encode(hash.finalize()) == artifact.sha512,
            "Invalid {name} package digest"
        );
    }
    Ok(json!({"platform":platform,"version":version,"desktop":m.desktop.is_some(),"verified":true}))
}

pub(crate) fn platform() -> Option<String> {
    npm::platform_package("@fliaping/cranibox")
        .ok()
        .and_then(|p| p.strip_prefix("@fliaping/cranibox-").map(str::to_owned))
        .filter(|platform| supports_direct(platform))
}

pub(crate) fn chunk(
    root: &Path,
    platform: &str,
    version: &str,
    kind: &str,
    index: u64,
) -> Result<Value> {
    let (_, m, dir) = exported(root, platform, version)?;
    let file = match kind {
        "runtime" => m.runtime,
        "desktop" => m.desktop.context("No desktop package")?,
        _ => anyhow::bail!("Unknown release artifact"),
    };
    let offset = index.checked_mul(CHUNK).context("Invalid index")?;
    ensure!(offset < file.size, "Invalid chunk offset");
    let mut input = fs::File::open(dir.join(format!("{kind}.tgz")))?;
    input.seek(SeekFrom::Start(offset))?;
    let mut bytes = vec![0; CHUNK.min(file.size - offset) as usize];
    input.read_exact(&mut bytes)?;
    Ok(json!({"data":STANDARD.encode(bytes)}))
}

pub(crate) struct Source {
    peers: PathBuf,
    node: String,
    manifest: Manifest,
    runtime: String,
    desktop: String,
}
impl Source {
    pub(crate) fn new(
        peers: PathBuf,
        node: String,
        envelope: Envelope,
        spec: &str,
        full: bool,
        entry: &str,
    ) -> Result<Self> {
        let manifest = envelope.verify(&platform().context("Unsupported platform")?, spec)?;
        ensure!(
            (!full && !cfg!(target_os = "android")) || manifest.desktop.is_some(),
            "Missing signed desktop package"
        );
        let config = agent_workspace_runtime::peers::config::Config::read(&peers)?;
        ensure!(
            config
                .routes
                .get(&node)
                .and_then(|r| r.target_identity.as_ref())
                .is_some_and(|p| p.verified),
            "A verified return route to the sender is required"
        );
        Ok(Self {
            peers,
            node,
            manifest,
            runtime: npm::platform_package(entry)?,
            desktop: npm::desktop_package(entry)?,
        })
    }
    fn artifact(&self, package: &str) -> Result<(&'static str, &Artifact)> {
        if package == self.runtime {
            return Ok(("runtime", &self.manifest.runtime));
        }
        ensure!(package == self.desktop, "Unexpected release package");
        Ok((
            "desktop",
            self.manifest
                .desktop
                .as_ref()
                .context("Missing desktop package")?,
        ))
    }
    pub fn resolve(&self, package: &str, spec: &str) -> Result<Release> {
        ensure!(
            spec == self.manifest.version,
            "Exact signed version required"
        );
        let (_, file) = self.artifact(package)?;
        Ok(Release {
            package: package.into(),
            version: spec.into(),
            tarball: String::new(),
            integrity: format!("sha512-{}", file.sha512),
        })
    }
    pub async fn download(
        &self,
        release: &Release,
        dest: &Path,
        max: u64,
        mut progress: impl FnMut(u64, Option<u64>),
    ) -> Result<()> {
        let (kind, file) = self.artifact(&release.package)?;
        ensure!(
            file.size <= max && self.manifest.version == release.version,
            "Invalid peer artifact"
        );
        let fleet = Fleet::new(self.peers.clone());
        let mut temp =
            tempfile::NamedTempFile::new_in(dest.parent().context("Missing release directory")?)?;
        let mut out = tokio::fs::File::from_std(temp.as_file_mut().try_clone()?);
        let mut hash = Sha512::new();
        let mut done = 0;
        progress(0, Some(file.size));
        while done < file.size {
            let path = format!(
                "/api/v1/nodes/{}/update/packages/{}/{}/{kind}/{}",
                self.node,
                self.manifest.platform,
                self.manifest.version,
                done / CHUNK
            );
            let value = fleet
                .get(&self.node, &path)
                .await
                .context("Fetching signed package from sender")?;
            let bytes =
                STANDARD.decode(value["data"].as_str().context("Missing release bytes")?)?;
            ensure!(
                bytes.len() as u64 == CHUNK.min(file.size - done),
                "Incomplete peer chunk"
            );
            out.write_all(&bytes).await?;
            hash.update(&bytes);
            done += bytes.len() as u64;
            progress(done, Some(file.size));
        }
        ensure!(
            STANDARD.encode(hash.finalize()) == file.sha512,
            "Signed peer package SHA-512 mismatch"
        );
        out.sync_all().await?;
        drop(out);
        temp.persist_noclobber(dest)?;
        Ok(())
    }
}

#[cfg(test)]
pub(crate) fn test_export(root: &Path, runtime: &[u8], desktop: Option<&[u8]>) -> PathBuf {
    use ed25519_dalek::{Signer, SigningKey};
    let platform = platform().unwrap();
    let dir = root.join("exports").join(&platform).join("1.0.1");
    fs::create_dir_all(&dir).unwrap();
    let artifact = |name: &str, bytes: &[u8]| {
        fs::write(dir.join(format!("{name}.tgz")), bytes).unwrap();
        Artifact {
            size: bytes.len() as u64,
            sha512: STANDARD.encode(Sha512::digest(bytes)),
        }
    };
    let manifest = serde_json::to_string(&Manifest {
        format: FORMAT.into(),
        platform,
        version: "1.0.1".into(),
        signer: String::new(),
        runtime: artifact("runtime", runtime),
        desktop: desktop.map(|b| artifact("desktop", b)),
    })
    .unwrap();
    let signature = STANDARD.encode(
        SigningKey::from_bytes(&[41; 32])
            .sign(manifest.as_bytes())
            .to_bytes(),
    );
    fs::write(
        dir.join("release.json"),
        serde_json::to_vec(&Envelope {
            manifest,
            signature,
        })
        .unwrap(),
    )
    .unwrap();
    dir
}
#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn exports_bind_version_platform_signature_and_bounds() {
        let Some(p) = platform() else { return };
        let temp = tempfile::tempdir().unwrap();
        let root = temp.path();
        test_export(root, &vec![8; CHUNK as usize + 1], None);
        let (mut env, _, _) = exported(root, &p, "1.0.1").unwrap();
        let ids = key_ids();
        let mut target =
            json!({"direct_platform":p,"direct_key":ids[1],"runtime":{"version":"1.0.0"}});
        assert!(offer(root, &target).is_none());
        assert!(attach(root, &target, &mut json!({"spec":"1.0.1"})).is_err());
        target["direct_keys"] = json!(ids);
        assert!(offer(root, &target).is_some());
        assert!(env.verify(&p, "1.0.2").is_err());
        let other = if p == "win32-x64" {
            "linux-x64-gnu"
        } else {
            "win32-x64"
        };
        assert!(env.verify(other, "1.0.1").is_err());
        env.manifest.push(' ');
        assert!(env.verify(&p, "1.0.1").is_err());
        assert_eq!(
            chunk(root, &p, "1.0.1", "runtime", 1).unwrap()["data"],
            "CA=="
        );
        for (kind, index) in [
            ("desktop", 0),
            ("../runtime", 0),
            ("runtime", 2),
            ("runtime", u64::MAX),
        ] {
            assert!(chunk(root, &p, "1.0.1", kind, index).is_err());
        }
        assert!(exported(root, "..", "1.0.1").is_err());
    }
}
