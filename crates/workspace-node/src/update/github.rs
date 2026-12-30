//! Official GitHub Releases. Asset names and download origins are fixed by the
//! release matrix. Only published assets with a GitHub SHA-256 digest qualify.
use super::{
    manager::Available,
    npm::{Registries, Release},
    version::Version,
};
use anyhow::{Context, Result, bail, ensure};
use serde_json::Value;

pub(super) const API: &str = "https://api.github.com/repos/fliaping/cranibox/releases";
pub(super) const DOWNLOAD: &str = "https://github.com/fliaping/cranibox/releases/download";

pub(super) fn filename(package: &str, version: &str) -> Result<String> {
    let name = match package.strip_prefix("@fliaping/cranibox-") {
        Some("darwin-arm64") => "cranibox-macos-arm64".into(),
        Some("darwin-x64") => "cranibox-macos-x86_64".into(),
        Some("linux-x64-gnu") => "cranibox-linux-x86_64".into(),
        Some("linux-arm64-gnu") => "cranibox-linux-arm64".into(),
        Some("win32-x64") => "cranibox-windows-x86_64.exe".into(),
        Some("desktop-darwin-arm64") => format!("Cranibox_{version}_aarch64.app.tar.gz"),
        Some("desktop-darwin-x64") => format!("Cranibox_{version}_x64.app.tar.gz"),
        Some("desktop-linux-x64-gnu") => format!("Cranibox_{version}_amd64.AppImage"),
        Some("desktop-win32-x64") => format!("Cranibox_{version}_x64-setup.exe"),
        Some("android-arm64") | Some("desktop-android-arm64") => {
            format!("cranibox-android-{version}-arm64.apk")
        }
        _ => bail!("Unsupported GitHub package {package}"),
    };
    Ok(name)
}

fn asset(release: &Value, package: &str, version: &str) -> Result<Release> {
    ensure!(
        release["draft"] == false && release["tag_name"] == format!("v{version}"),
        "GitHub release tag mismatch"
    );
    let name = filename(package, version)?;
    let file = release["assets"]
        .as_array()
        .context("Missing GitHub assets")?
        .iter()
        .find(|asset| asset["name"] == name && asset["state"] == "uploaded")
        .with_context(|| format!("GitHub v{version} is missing {name}"))?;
    let integrity = file["digest"]
        .as_str()
        .context("GitHub asset has no digest")?;
    ensure!(
        integrity
            .strip_prefix("sha256:")
            .is_some_and(|s| s.len() == 64 && s.bytes().all(|b| b.is_ascii_hexdigit())),
        "Invalid GitHub SHA-256 digest"
    );
    Ok(Release {
        package: package.into(),
        version: version.into(),
        tarball: format!("{DOWNLOAD}/v{version}/{name}"),
        integrity: integrity.into(),
    })
}

fn channels(releases: &Value, package: &str, desktop: Option<&str>) -> Result<Available> {
    filename(package, "1.0.0")?;
    let mut found = Available::default();
    for release in releases.as_array().context("Invalid GitHub release list")? {
        let Some(version) = release["tag_name"]
            .as_str()
            .and_then(|tag| tag.strip_prefix('v'))
        else {
            continue;
        };
        let Ok(parsed) = Version::parse(version) else {
            continue;
        };
        if version.contains('+')
            || asset(release, package, version).is_err()
            || desktop.is_some_and(|name| asset(release, name, version).is_err())
        {
            continue;
        }
        let slot = if parsed.is_dev() {
            &mut found.dev
        } else if version.contains('-') || release["prerelease"] != false {
            &mut found.next
        } else {
            &mut found.latest
        };
        if slot
            .as_deref()
            .is_none_or(|old| Version::parse(old).is_ok_and(|v| parsed > v))
        {
            *slot = Some(version.into());
        }
    }
    Ok(found)
}

async fn releases(registries: &Registries) -> Result<Value> {
    registries
        .metadata(format!("{API}?per_page=100").parse()?)
        .await
}

pub(super) async fn versions(registries: &Registries, package: &str) -> Result<Available> {
    channels(&releases(registries).await?, package, None)
}

pub(super) async fn desktop_versions(
    registries: &Registries,
    runtime: &str,
    desktop: &str,
) -> Result<(Available, Available)> {
    let releases = releases(registries).await?;
    let standalone = channels(&releases, runtime, None)?;
    let paired = channels(&releases, runtime, Some(desktop))?;
    Ok((standalone, paired))
}

pub(super) async fn resolve(registries: &Registries, package: &str, spec: &str) -> Result<Release> {
    let version = match spec {
        "dev" | "next" | "latest" => {
            let available = versions(registries, package).await?;
            match spec {
                "dev" => available.dev,
                "next" => available.next,
                _ => available.latest,
            }
            .with_context(|| format!("No GitHub release for {package} on {spec}"))?
        }
        _ => {
            Version::parse(spec)?;
            ensure!(!spec.contains('+'), "Unsupported release tag");
            spec.to_owned()
        }
    };
    let release = registries
        .metadata(format!("{API}/tags/v{version}").parse()?)
        .await?;
    asset(&release, package, &version)
}

#[cfg(test)]
mod tests {
    use super::*;
    use serde_json::json;

    #[test]
    fn published_channels_require_the_right_platform_and_digest() {
        let runtime = "@fliaping/cranibox-darwin-arm64";
        let desktop = "@fliaping/cranibox-desktop-darwin-arm64";
        let asset_info = |name: &str| json!({"name":name,"state":"uploaded","digest":format!("sha256:{}", "a".repeat(64))});
        let cli = asset_info("cranibox-macos-arm64");
        let app = asset_info("Cranibox_1.2.2_aarch64.app.tar.gz");
        let releases = json!([
            {"tag_name":"v1.3.0","draft":true,"prerelease":false,"assets":[cli]},
            {"tag_name":"v1.2.4","draft":false,"prerelease":false,"assets":[{"name":"cranibox-macos-arm64","state":"uploaded"}]},
            {"tag_name":"v1.2.3-dev.7","draft":false,"prerelease":true,"assets":[cli]},
            {"tag_name":"v1.2.2","draft":false,"prerelease":false,"assets":[cli,app]},
        ]);
        let all = channels(&releases, runtime, None).unwrap();
        assert_eq!(all.latest.as_deref(), Some("1.2.2"));
        assert_eq!(all.dev.as_deref(), Some("1.2.3-dev.7"));
        let full = channels(&releases, runtime, Some(desktop)).unwrap();
        assert_eq!(full.latest, all.latest);
        assert!(full.dev.is_none());
        assert!(asset(&releases[3], desktop, "1.2.1").is_err());
    }
}
