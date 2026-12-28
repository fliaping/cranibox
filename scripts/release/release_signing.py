"""Bind the GitHub files and the native trees npm redistributes to one signature."""
import json
from pathlib import Path
import shutil
import subprocess

from release_common import ROOT, sha256, verified_assets

SIGNATURE = "release-signature.json"
TOOL = ROOT / "scripts/release/signature.mjs"


def signature(command, data):
    result = subprocess.run(["node", TOOL, command], input=data, capture_output=True)
    if result.returncode:
        raise ValueError(f"Failed to {command} the distribution signature. Check the pinned release keys.")
    return result.stdout


def payloads(directory, plan, version):
    packages = {}
    for entry in plan:
        path = directory / entry
        manifest = json.loads((path / "package.json").read_text())
        if manifest["version"] != version:
            raise ValueError(f"Unexpected package version for {entry}")
        native = path / ("app" if entry.startswith("desktop-") else "bin")
        files = {}
        for file in sorted(native.rglob("*")):
            if file.is_symlink():
                raise ValueError(f"Unsafe native file {file}")
            if file.is_file() and file.name != ".DS_Store":
                files[file.relative_to(path).as_posix()] = sha256(file)
        if not files or manifest["name"] in packages:
            raise ValueError(f"Missing or duplicate native package {entry}")
        packages[manifest["name"]] = files
    return packages


def prepare(assets, directory, plan, version, sign):
    path = assets / SIGNATURE
    files = {p.name: sha256(p) for p in verified_assets(assets) if p.name not in (SIGNATURE, "SHA256SUMS")}
    manifest = {"format": "cranibox-distribution-v1", "version": version, "assets": files,
                "packages": payloads(directory, plan, version)}
    if sign:
        if path.exists():
            raise ValueError("This release already has a signature.")
        body = json.dumps(manifest, sort_keys=True, separators=(",", ":")).encode()
        path.write_bytes(signature("sign", body))
        with (assets / "SHA256SUMS").open("a") as stream:
            stream.write(f"{sha256(path)}  {SIGNATURE}\n")
    if json.loads(signature("verify", path.read_bytes())) != manifest:
        raise ValueError("Release assets or packaged files differ from the signed distribution.")
    for entry in plan:
        package = directory / entry
        shutil.copyfile(path, package / SIGNATURE)
        metadata = package / "package.json"
        info = json.loads(metadata.read_text())
        info["files"].append(SIGNATURE)
        if entry == "cli":
            info["craniboxHashes"] = {name: hashes for name, hashes in manifest["packages"].items()
                                      if name in info["optionalDependencies"]}
        metadata.write_text(json.dumps(info, indent=2) + "\n")


def verify_prepared(directory):
    """Recheck every native file after downloading the prepared Actions artifact."""
    plan = json.loads((directory / "publish-plan.json").read_text())
    envelope = (directory / "cli" / SIGNATURE).read_bytes()
    signed = json.loads(signature("verify", envelope))
    if signed["format"] != "cranibox-distribution-v1" or payloads(directory, plan, signed["version"]) != signed["packages"]:
        raise ValueError("Prepared npm files differ from the signed distribution.")
    if any((directory / entry / SIGNATURE).read_bytes() != envelope for entry in plan):
        raise ValueError("Mixed release signatures in npm packages.")
