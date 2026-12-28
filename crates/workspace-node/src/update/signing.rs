//! Trust anchors are versioned with the client. An online signer cannot sign a peer export.
use super::{direct::Envelope, npm::Release};
use anyhow::{Context, Result, ensure};
use base64::{Engine as _, engine::general_purpose::STANDARD};
use ed25519_dalek::{Signature, VerifyingKey};
use serde::Deserialize;
use sha2::{Digest, Sha256};
use std::{collections::BTreeMap, fs, path::Path, sync::OnceLock};

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct Keys {
    peer: Vec<String>,
    distribution: Vec<String>,
}

struct Trust {
    peer: Vec<VerifyingKey>,
    distribution: Vec<VerifyingKey>,
}

fn decode(encoded: Vec<String>) -> Result<Vec<VerifyingKey>> {
    ensure!(!encoded.is_empty(), "Empty release key set");
    encoded
        .into_iter()
        .map(|key| {
            let bytes = STANDARD.decode(key)?;
            let key = VerifyingKey::from_bytes(bytes.as_slice().try_into()?)?;
            ensure!(!key.is_weak(), "Invalid release key");
            Ok(key)
        })
        .collect()
}

fn trust() -> &'static Trust {
    static KEYS: OnceLock<Trust> = OnceLock::new();
    KEYS.get_or_init(|| {
        let keys: Keys =
            serde_json::from_str(include_str!("release-keys.json")).expect("release keys");
        let keys = Trust {
            peer: decode(keys.peer).expect("peer keys"),
            distribution: decode(keys.distribution).expect("distribution keys"),
        };
        assert!(keys.peer.iter().all(|k| !keys.distribution.contains(k)));
        #[cfg(test)]
        let keys = {
            let mut keys = keys;
            keys.peer.insert(
                0,
                ed25519_dalek::SigningKey::from_bytes(&[41; 32]).verifying_key(),
            );
            keys.distribution
                .push(ed25519_dalek::SigningKey::from_bytes(&[42; 32]).verifying_key());
            keys
        };
        keys
    })
}

fn id(key: &VerifyingKey) -> String {
    STANDARD.encode(Sha256::digest(key.as_bytes()))
}

pub(super) fn peer_ids() -> Vec<String> {
    trust().peer.iter().map(id).collect()
}

fn signer<'a>(envelope: &Envelope, keys: &'a [VerifyingKey]) -> Result<&'a VerifyingKey> {
    let signature = Signature::from_slice(&STANDARD.decode(&envelope.signature)?)?;
    keys.iter()
        .find(|key| {
            key.verify_strict(envelope.manifest.as_bytes(), &signature)
                .is_ok()
        })
        .context("Invalid release signature")
}

pub(super) fn peer_signer(envelope: &Envelope) -> Result<String> {
    signer(envelope, &trust().peer).map(id)
}

type Digests = BTreeMap<String, String>;

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct Distribution {
    format: String,
    version: String,
    assets: Digests,
    packages: BTreeMap<String, Digests>,
}

fn distribution(envelope: Envelope, version: &str) -> Result<Distribution> {
    signer(&envelope, &trust().distribution)?;
    let signed: Distribution = serde_json::from_str(&envelope.manifest)?;
    ensure!(
        signed.format == "cranibox-distribution-v1" && signed.version == version,
        "Signed distribution does not match requested version"
    );
    Ok(signed)
}

pub(super) fn github(envelope: Envelope, release: &Release, name: &str) -> Result<()> {
    let signed = distribution(envelope, &release.version)?;
    let hash = signed.assets.get(name).context("Unsigned GitHub asset")?;
    ensure!(
        release.integrity == format!("sha256:{hash}"),
        "GitHub asset differs from signed release"
    );
    Ok(())
}

// Hash the native file set, not npm's container metadata, which npm rewrites on publish.
pub(crate) fn digests(root: &Path, directory: &str) -> Result<Digests> {
    let mut pending = vec![directory.to_owned()];
    let mut files = Digests::new();
    while let Some(dir) = pending.pop() {
        for entry in fs::read_dir(root.join(&dir))? {
            let entry = entry?;
            let name = entry.file_name();
            let name = name.to_str().context("Invalid native package path")?;
            let relative = format!("{dir}/{name}");
            let kind = entry.file_type()?;
            if kind.is_dir() {
                pending.push(relative);
            } else {
                ensure!(kind.is_file(), "Unexpected native package entry");
                let mut hash = Sha256::new();
                std::io::copy(&mut fs::File::open(entry.path())?, &mut hash)?;
                files.insert(relative, format!("{:x}", hash.finalize()));
            }
        }
    }
    Ok(files)
}

pub(super) fn npm(root: &Path, release: &Release, directory: &str) -> Result<()> {
    let path = root.join("release-signature.json");
    let meta = fs::symlink_metadata(&path).context("Missing npm release signature")?;
    ensure!(
        meta.is_file() && meta.len() <= 1024 * 1024,
        "Invalid npm signature file"
    );
    let signed = distribution(serde_json::from_slice(&fs::read(path)?)?, &release.version)?;
    let expected = signed
        .packages
        .get(&release.package)
        .context("Unsigned npm package")?;
    ensure!(
        root.join(directory).is_dir(),
        "runtime executable is missing or application directory unavailable"
    );
    ensure!(
        !expected.is_empty() && &digests(root, directory)? == expected,
        "Native files differ from signed npm release"
    );
    Ok(())
}

#[cfg(test)]
fn signed_test_manifest(value: serde_json::Value) -> Envelope {
    use ed25519_dalek::{Signer, SigningKey};
    let manifest = value.to_string();
    let signature = SigningKey::from_bytes(&[42; 32]).sign(manifest.as_bytes());
    Envelope {
        manifest,
        signature: STANDARD.encode(signature.to_bytes()),
    }
}

#[cfg(test)]
pub(crate) fn sign_fixture<W: std::io::Write>(
    archive: &mut tar::Builder<W>,
    package: &str,
    version: &str,
    files: &[(&str, &[u8])],
) {
    let hashes: Digests = files
        .iter()
        .map(|(path, bytes)| (path.to_string(), format!("{:x}", Sha256::digest(bytes))))
        .collect();
    sign_hashes(archive, package, version, hashes);
}

#[cfg(test)]
pub(crate) fn sign_hashes<W: std::io::Write>(
    archive: &mut tar::Builder<W>,
    package: &str,
    version: &str,
    hashes: Digests,
) {
    use serde_json::json;
    let signed = signed_test_manifest(
        json!({"format":"cranibox-distribution-v1", "version":version, "assets":{}, "packages":{(package): hashes}}),
    );
    let body = serde_json::to_vec(&signed).unwrap();
    let mut header = tar::Header::new_gnu();
    header.set_size(body.len() as u64);
    header.set_mode(0o644);
    header.set_cksum();
    archive
        .append_data(
            &mut header,
            "package/release-signature.json",
            body.as_slice(),
        )
        .unwrap();
}

#[cfg(test)]
mod tests {
    use super::*;
    use serde_json::json;

    #[test]
    fn signature_binds_version_asset_package_and_entire_native_tree() {
        let temp = tempfile::tempdir().unwrap();
        let root = temp.path();
        fs::create_dir(root.join("bin")).unwrap();
        fs::write(root.join("bin/tool"), b"good").unwrap();
        let hash = format!("{:x}", Sha256::digest(b"good"));
        let mut release = Release {
            package: "cli".into(),
            version: "1.3.1".into(),
            tarball: String::new(),
            integrity: format!("sha256:{hash}"),
        };
        let signed = signed_test_manifest(
            json!({"format":"cranibox-distribution-v1", "version":"1.3.1", "assets":{"tool":hash}, "packages":{"cli":{"bin/tool":hash}}}),
        );
        assert!(peer_signer(&signed).is_err());
        github(signed.clone(), &release, "tool").unwrap();
        assert!(github(signed.clone(), &release, "other").is_err());
        release.integrity.push('0');
        assert!(github(signed.clone(), &release, "tool").is_err());
        assert!(npm(root, &release, "bin").is_err());
        fs::write(
            root.join("release-signature.json"),
            serde_json::to_vec(&signed).unwrap(),
        )
        .unwrap();
        npm(root, &release, "bin").unwrap();
        fs::write(root.join("bin/extra.dll"), b"extra").unwrap();
        assert!(npm(root, &release, "bin").is_err());
        fs::remove_file(root.join("bin/extra.dll")).unwrap();
        release.package = "other".into();
        assert!(npm(root, &release, "bin").is_err());
        release.package = "cli".into();
        release.version = "1.3.2".into();
        assert!(npm(root, &release, "bin").is_err());
        release.version = "1.3.1".into();
        fs::write(root.join("bin/tool"), b"changed").unwrap();
        assert!(npm(root, &release, "bin").is_err());
        let mut invalid = signed;
        invalid.manifest.push(' ');
        assert!(distribution(invalid, "1.3.1").is_err());
    }
}
