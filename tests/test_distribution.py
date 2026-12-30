"""Offline package installation, process forwarding and resumable publication."""
import base64
from contextlib import redirect_stdout
import hashlib
import importlib.util
import io
import json
import os
from pathlib import Path
import shutil
import signal
import subprocess
import sys
import tempfile
import tarfile
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts/release"))
from release_common import (
    PLATFORMS, DESKTOP_PLATFORMS, CLI_ARTIFACTS, build_version, check_binary, dev_version, sha256,
    verified_assets, version_for_tag,
)


def load(name):
    spec = importlib.util.spec_from_file_location(name, ROOT / f"scripts/release/{name}.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def packed(directory, filename):
    """What `npm pack --json` reports for a package that ships every file in it."""
    files = [{"path": path.relative_to(directory).as_posix()} for path in Path(directory).rglob("*") if path.is_file()]
    return json.dumps([{"filename": filename, "files": files}])


builder = load("build-npm")
CLI_PACKAGES = len(PLATFORMS) + 1  # platform packages plus the entry package
NPM_PACKAGES = CLI_PACKAGES + len(DESKTOP_PLATFORMS)
collector = load("collect-assets")
npm_publisher = load("publish-npm")
stage_approver = load("approve-staged")


FAKE_NPM = r'''
import base64
import hashlib
import json
from pathlib import Path
import sys

root = Path(__file__).parent
state_path = root / 'state.json'
state = json.loads(state_path.read_text())
args = sys.argv[1:]
logged = args.copy()
if '--otp' in logged:
    logged[logged.index('--otp') + 1] = '<redacted>'
with (root / 'calls.jsonl').open('a') as stream:
    stream.write(json.dumps(logged) + '\n')
payload = b'deterministic packed data'
integrity = 'sha512-' + base64.b64encode(hashlib.sha512(payload).digest()).decode()
if args[0] == 'pack':
    filename = Path.cwd().name + '.tgz'
    (Path(args[args.index('--pack-destination') + 1]) / filename).write_bytes(payload)
    files = [{'path': path.relative_to(Path.cwd()).as_posix()} for path in Path.cwd().rglob('*') if path.is_file()]
    print(json.dumps([{'filename': filename, 'files': files}]))
elif args[:2] == ['stage', 'list']:
    if state.get('list_error'):
        print(json.dumps({'error': {'code': state['list_error']}}))
        sys.exit(1)
    records = [item for item in state.get('stages', []) if item['name'] == args[2]]
    print(json.dumps(state.get('lists', {}).get(args[2], records)))
elif args[:2] == ['stage', 'view']:
    print(json.dumps(state['views'][args[2]]))
elif args[:2] == ['stage', 'publish']:
    package = Path(args[2])
    assert package.is_dir(), 'stage must receive an unpacked directory'
    if '--dry-run' not in args:
        manifest = json.loads((package / 'package.json').read_text())
        state.setdefault('stages', []).append(dict(
            id='stage-' + package.name, name=manifest['name'], version=manifest['version'],
            tag=args[args.index('--tag') + 1], integrity=integrity))
        state_path.write_text(json.dumps(state))
elif args[0] == 'stage' and args[1] in ('approve', 'reject'):
    assert args[args.index('--otp') + 1] == '123456' if '--otp' in args else args[args.index('--auth-type') + 1] == 'web'
    if state.get('fail_action'):
        # Deliberately hostile child output must never reach the operator.
        print(args[args.index('--otp') + 1])
        print(args[args.index('--otp') + 1], file=sys.stderr)
        sys.exit(1)
    assert any(item['id'] == args[2] for item in state['stages'])
    state['stages'] = [item for item in state['stages'] if item['id'] != args[2]]
    state_path.write_text(json.dumps(state))
else:
    sys.exit('Unexpected fake npm command')
'''


def fixtures(directory):
    directory.mkdir()
    for target, (filename, _, _) in PLATFORMS.items():
        header = bytearray(128)
        if target.startswith("linux"):
            header[:6] = b"\x7fELF\x02\x01"
            header[18:20] = (183 if "arm64" in target else 62).to_bytes(2, "little")
        elif target.startswith("darwin"):
            cpu = 0x01000007 if target == "darwin-x64" else 0x0100000C
            header[:8] = b"\xcf\xfa\xed\xfe" + cpu.to_bytes(4, "little")
        else:
            header[:2] = b"MZ"
            header[60:64] = (64).to_bytes(4, "little")
            header[64:70] = b"PE\0\0\x64\x86"
        (directory / filename).write_bytes(header)
    (directory / "Cranibox installer.dmg").write_bytes(b"fixture desktop installer")
    checksums(directory)
    return directory


def checksums(directory):
    (directory / "SHA256SUMS").write_text("".join(
        f"{sha256(file)}  {file.name}\n" for file in sorted(directory.iterdir()) if file.name != "SHA256SUMS"))


class DistributionTests(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix="cranibox packages ", dir=ROOT / "scripts/release")
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name)
        self.assets = fixtures(self.root / "assets")
        self.version = json.loads((ROOT / "npm/cli/package.json").read_text())["version"]
        self.tag = "v" + self.version

    def npm_environment(self):
        # Keep credentials, user configuration, caches and network out of fixtures.
        environment = {key: os.environ[key] for key in
                       ("PATH", "SystemRoot", "COMSPEC", "PATHEXT", "TMPDIR", "TEMP", "TMP") if key in os.environ}
        for name in ("user.npmrc", "global.npmrc"):
            (self.root / name).touch()
        environment.update(npm_config_update_notifier="false", npm_config_offline="true",
                           npm_config_cache=str(self.root / "cache"),
                           npm_config_userconfig=str(self.root / "user.npmrc"),
                           npm_config_globalconfig=str(self.root / "global.npmrc"))
        return environment

    def fake_npm(self, state=None):
        directory = self.root / "fake-npm"
        directory.mkdir(exist_ok=True)
        executable = directory / "npm"
        executable.write_text(f"#!{sys.executable}\n" + FAKE_NPM)
        executable.chmod(0o755)
        if os.name == "nt":
            (directory / "npm.cmd").write_text(f'@"{sys.executable}" "{executable}" %*\n')
        (directory / "state.json").write_text(json.dumps(state or {}))
        (directory / "calls.jsonl").write_text("")
        environment = self.npm_environment()
        environment["PATH"] = str(directory) + os.pathsep + environment.get("PATH", "")
        environment["PYTHONDONTWRITEBYTECODE"] = "1"
        return environment

    def fake_calls(self):
        return [json.loads(line) for line in (self.root / "fake-npm/calls.jsonl").read_text().splitlines()]

    def stage_fixtures(self, package_name="@fliaping/cranibox", *, cli_only=False):
        names = stage_approver.package_names(package_name)
        if cli_only:
            names = [f"{package_name}-{target}" for target in PLATFORMS] + [package_name]
        integrity = "sha512-" + base64.b64encode(hashlib.sha512(b"deterministic packed data").digest()).decode()
        return [dict(id=f"stage-{index}", name=name, version="99.0.0-dev.42", tag="dev", integrity=integrity)
                for index, name in enumerate(names)]

    def publish_with_fake(self, output, environment, published=None, **kwargs):
        run = subprocess.run
        stdout = io.StringIO()
        with patch.object(npm_publisher.subprocess, "run", side_effect=lambda command, **options: run(command, env=environment, **options)), \
                patch.object(npm_publisher, "existing_integrity", return_value=published), redirect_stdout(stdout):
            npm_publisher.publish(output, mode="stage", **kwargs)
        return stdout.getvalue()

    def approve_with_fake(self, environment, *args):
        return subprocess.run([sys.executable, str(ROOT / "scripts/release/approve-staged.py"), *args],
                              env=environment, capture_output=True, text=True, timeout=10)

    def test_checksum_manifest_rejects_changed_extra_and_unsafe_files(self):
        verified_assets(self.assets)
        file = self.assets / "Cranibox installer.dmg"
        file.write_bytes(b"changed")
        with self.assertRaisesRegex(ValueError, "Checksum mismatch"):
            verified_assets(self.assets)
        checksums(self.assets)
        (self.assets / "unlisted").touch()
        with self.assertRaisesRegex(ValueError, "do not match"):
            verified_assets(self.assets)
        (self.assets / "SHA256SUMS").write_text("0" * 64 + "  ../outside\n")
        with self.assertRaisesRegex(ValueError, "Unsafe"):
            verified_assets(self.assets)

    def test_version_and_actual_architecture_are_checked(self):
        for invalid in ["main", "v01.2.3", "v1.2.3-beta.01", "v1.2.3+build", "v1.2.3;echo"]:
            with self.subTest(invalid=invalid), self.assertRaises(ValueError):
                version_for_tag(invalid)
        self.assertEqual(version_for_tag("v1.2.3-beta.1"), "1.2.3-beta.1")
        with self.assertRaisesRegex(ValueError, "does not match"):
            check_binary(self.assets / "cranibox-macos-arm64", "linux-x64-gnu")
        with self.assertRaisesRegex(ValueError, "does not match"):
            check_binary(self.assets / "cranibox-macos-x86_64", "darwin-arm64")
        with self.assertRaisesRegex(ValueError, "does not match"):
            check_binary(self.assets / "cranibox-macos-arm64", "darwin-x64")
        with self.assertRaisesRegex(ValueError, "does not match"):
            builder.build(self.assets, self.root / "bad-version", "v99.0.0")

    def test_generated_packages_pin_versions_and_support_custom_scope(self):
        output = self.root / "npm"
        plan = builder.build(self.assets, output, self.tag, "@example/cranibox")
        self.assertEqual(plan[-1], "cli")
        manifest = json.loads((output / "cli/package.json").read_text())
        self.assertEqual(set(manifest["optionalDependencies"].values()), {self.version})
        self.assertNotIn("scripts", manifest)
        for target, package in manifest["craniboxPlatforms"].items():
            self.assertEqual(package, f"@example/cranibox-{target}")
            native = json.loads((output / f"cli-{target}/package.json").read_text())
            self.assertEqual(native["name"], package)
            self.assertEqual(native["version"], self.version)
            self.assertTrue((output / f"cli-{target}/LICENSE").is_file())
            self.assertNotIn("bin", native)
        with self.assertRaisesRegex(ValueError, "not empty"):
            builder.build(self.assets, output, self.tag)

    def fake_apps(self, bundle_member=None, apps=None):
        """The desktop CI artifacts, merged: installers and the macOS bundle archive."""
        apps = apps or self.root / "apps"
        for directory in ("appimage", "deb", "nsis", "dmg", "app"):
            (apps / directory).mkdir(parents=True, exist_ok=True)
        (apps / "appimage/Cranibox_99.0.0_amd64.AppImage").write_bytes(b"\x7fELF app")
        (apps / "deb/Cranibox_99.0.0_amd64.deb").write_bytes(b"!<arch> deb")
        (apps / "nsis/Cranibox_99.0.0_x64-setup.exe").write_bytes(b"MZ setup")
        (apps / "dmg/Cranibox_99.0.0_aarch64.dmg").write_bytes(b"disk image")
        bundle = self.root / "bundle"
        shutil.rmtree(bundle, ignore_errors=True)
        (bundle / "Cranibox.app/Contents/MacOS").mkdir(parents=True)
        (bundle / "Cranibox.app/Contents/Info.plist").write_text("<plist/>")
        program = bundle / "Cranibox.app/Contents/MacOS/cranibox"
        program.write_bytes(b"\xcf\xfa\xed\xfe")
        program.chmod(0o755)
        with tarfile.open(apps / "app/Cranibox_99.0.0_aarch64.app.tar.gz", "w:gz") as archive:
            archive.add(bundle / "Cranibox.app", "Cranibox.app")
            if bundle_member:
                archive.addfile(bundle_member)
        (apps / "dmg/Cranibox_99.0.0_x64.dmg").write_bytes(b"intel disk image")
        shutil.copyfile(apps / "app/Cranibox_99.0.0_aarch64.app.tar.gz",
                        apps / "app/Cranibox_99.0.0_x64.app.tar.gz")
        return apps

    def test_desktop_app_packages_publish_before_runtime_tags(self):
        output = self.root / "npm"
        plan = builder.build(self.assets, output, version="99.0.0-dev.42", apps=self.fake_apps())
        self.assertEqual(plan[-1], "cli")
        names = [json.loads((output / entry / "package.json").read_text())["name"] for entry in plan]
        self.assertEqual(names, stage_approver.package_names("@fliaping/cranibox"))
        self.assertEqual(plan[:len(DESKTOP_PLATFORMS)], [f"desktop-{target}" for target in DESKTOP_PLATFORMS])
        for target in DESKTOP_PLATFORMS:
            manifest = json.loads((output / f"desktop-{target}/package.json").read_text())
            self.assertEqual(manifest["name"], f"@fliaping/cranibox-desktop-{target}")
            self.assertEqual(manifest["version"], "99.0.0-dev.42")
            self.assertNotIn("bin", manifest)
        app = output / "desktop-darwin-arm64/app/Cranibox.app/Contents"
        self.assertTrue((app / "Info.plist").is_file())
        self.assertTrue(os.access(app / "MacOS/cranibox", os.X_OK))
        self.assertTrue(os.access(output / "desktop-linux-x64-gnu/app/Cranibox.AppImage", os.X_OK))
        self.assertEqual((output / "desktop-win32-x64/app/cranibox-setup.exe").read_bytes(), b"MZ setup")
        intel = output / "desktop-darwin-x64/app/Cranibox.app/Contents"
        self.assertTrue((intel / "Info.plist").is_file())
        self.assertTrue(os.access(intel / "MacOS/cranibox", os.X_OK))
        self.assertIn("@fliaping/cranibox-desktop-darwin-x64", stage_approver.package_names("@fliaping/cranibox"))
        self.assertIn("@fliaping/cranibox-desktop-win32-x64", stage_approver.package_names("@fliaping/cranibox"))

    @unittest.skipUnless(shutil.which("npm"), "npm is not installed")
    def test_desktop_packages_ship_their_app(self):
        output = self.root / "npm"
        builder.build(self.assets, output, version="99.0.0-dev.42", apps=self.fake_apps())
        for target in DESKTOP_PLATFORMS:
            package = output / f"desktop-{target}"
            result = subprocess.run(["npm", "pack", "--dry-run", "--json", "--ignore-scripts"], cwd=package,
                                    env=self.npm_environment(), text=True, capture_output=True, check=True)
            report = json.loads(result.stdout)
            report = (list(report.values()) if isinstance(report, dict) else report)[0]
            self.assertTrue(any(file["path"].startswith("app/") for file in report["files"]), target)
            npm_publisher.check_packed(package, report)
        # A package whose files list leaves out prepared content is refused before publishing.
        report["files"] = [file for file in report["files"] if not file["path"].startswith("app/")]
        with self.assertRaisesRegex(ValueError, "left out"):
            npm_publisher.check_packed(package, report)

    def test_desktop_app_bundles_reject_links_and_missing_apps(self):
        link = tarfile.TarInfo("Cranibox.app/Contents/link")
        link.type, link.linkname = tarfile.SYMTYPE, "/etc/passwd"
        with self.assertRaisesRegex(ValueError, "only files and directories"):
            builder.build(self.assets, self.root / "linked", version="99.0.0-dev.42", apps=self.fake_apps(link))
        (self.root / "apps/nsis/Cranibox_99.0.0_x64-setup.exe").unlink()
        with self.assertRaisesRegex(ValueError, "Expected one desktop app .*found 0"):
            builder.build(self.assets, self.root / "missing", version="99.0.0-dev.42", apps=self.root / "apps")
        for name in ("a", "b"):
            (self.root / f"apps/nsis/Cranibox_{name}_x64-setup.exe").write_bytes(b"MZ setup")
        with self.assertRaisesRegex(ValueError, "Expected one desktop app .*found 2"):
            builder.build(self.assets, self.root / "twice", version="99.0.0-dev.42", apps=self.root / "apps")

    def test_dev_versions_sort_above_the_release_they_follow(self):
        self.assertEqual(dev_version("1.1.0", 7), "1.1.1-dev.7")
        self.assertEqual(dev_version("1.2.0-beta.1", 9), "1.2.0-beta.1.dev.9")
        for bad in ("1.1", "1.1.0+build"):
            with self.assertRaises(ValueError):
                dev_version(bad, 1)
        for bad in (0, "07", "x", -1):
            with self.assertRaises(ValueError):
                dev_version("1.1.0", bad)

    def test_version_override_pins_every_package_and_skips_source_version_check(self):
        output = self.root / "npm"
        version = "99.2.3-dev.42"
        plan = builder.build(self.assets, output, "v0.0.0", version=version)
        self.assertEqual(len(plan), CLI_PACKAGES)
        self.assertEqual(plan[-1], "cli")
        for entry in plan:
            manifest = json.loads((output / entry / "package.json").read_text())
            self.assertEqual(manifest["version"], version)
        self.assertEqual(manifest["optionalDependencies"],
                         {f"@fliaping/cranibox-{target}": version for target in PLATFORMS})

    def test_version_override_rejects_bad_semver_and_build_metadata(self):
        for version in ("", "v1.2.3", "1.2", "01.2.3", "1.2.3-dev.01", "1.2.3+build",
                        "1.2.3-dev.1+build", "1.2.3-", "1.2.3-dev..1", "1.2.3;echo", "1.２.3"):
            with self.subTest(version=version), self.assertRaises(ValueError):
                builder.build(self.assets, self.root / "invalid", version=version)
        self.assertFalse((self.root / "invalid").exists())
        with self.assertRaisesRegex(ValueError, "Provide --tag or --version"):
            builder.build(self.assets, self.root / "invalid")

    def test_unsigned_version_cannot_be_redistributed(self):
        output = self.root / "npm"
        result = subprocess.run([sys.executable, str(ROOT / "scripts/release/build-npm.py"),
                                 "--assets", str(self.assets), "--output", str(output),
                                 "--version", "99.0.0-dev.42", "--require-signature"], capture_output=True, text=True)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("release-signature.json", result.stderr)

    def test_distribution_signature_binds_packaged_files_and_version(self):
        import release_signing
        signer = self.root / "scripts/release/signature.mjs"
        signer.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(release_signing.TOOL, signer)
        path = self.root / "ci-test.pem"
        public = subprocess.check_output(["node", str(ROOT / "scripts/release/direct.mjs"), "init"],
                                         env={**os.environ, "CRANIBOX_RELEASE_KEY_FILE": str(path)}, text=True).strip()
        keys = self.root / "crates/workspace-node/src/update/release-keys.json"
        keys.parent.mkdir(parents=True, exist_ok=True)
        keys.write_text(json.dumps({"peer": [], "distribution": [public]}))
        output = self.root / "signed"
        version = "99.0.0-dev.42"
        plan = builder.build(self.assets, output, version=version)
        with patch.object(release_signing, "TOOL", signer):
            with patch.dict(os.environ, CRANIBOX_RELEASE_SIGNING_KEY=path.read_text()):
                release_signing.prepare(self.assets, output, plan, version, True)
            release_signing.verify_prepared(output)
            rebuilt = self.root / "repacked"
            builder.build(self.assets, rebuilt, version=version)
            release_signing.prepare(self.assets, rebuilt, plan, version, False)
            release_signing.verify_prepared(rebuilt)
            (rebuilt / plan[0] / "bin/extra.dll").write_bytes(b"modified")
            with self.assertRaisesRegex(ValueError, "signed distribution"):
                release_signing.verify_prepared(rebuilt)
            with self.assertRaisesRegex(ValueError, "version"):
                release_signing.prepare(self.assets, rebuilt, plan, "1.0.0", False)

    def test_collect_cli_artifacts_with_installers_and_licenses(self):
        artifacts = self.root / "artifacts"
        # These names are the upload-artifact contract, including Windows .exe.
        for filename, os_name, _ in PLATFORMS.values():
            directory = artifacts / CLI_ARTIFACTS[filename]
            directory.mkdir(parents=True)
            shutil.copyfile(self.assets / filename, directory / filename)
            (directory / filename).chmod(0o644)
        desktop = artifacts / "cranibox-desktop-macos-latest/bundle/dmg"
        desktop.mkdir(parents=True)
        shutil.copyfile(self.assets / "Cranibox installer.dmg", desktop / "Cranibox installer.dmg")
        self.fake_apps(apps=artifacts / "cranibox-desktop-all")
        app_files = {"Cranibox_99.0.0_amd64.AppImage", "Cranibox_99.0.0_amd64.deb", "Cranibox_99.0.0_x64-setup.exe",
                     "Cranibox_99.0.0_aarch64.dmg", "Cranibox_99.0.0_aarch64.app.tar.gz",
                     "Cranibox_99.0.0_x64.dmg", "Cranibox_99.0.0_x64.app.tar.gz"}
        for installers in (False, True):
            with self.subTest(installers=installers):
                output = self.root / f"collected-{installers}"
                collector.collect(artifacts, output, installers=installers)
                expected = {filename for filename, _, _ in PLATFORMS.values()} | {"LICENSE", "SHA256SUMS", "NOTICE", "MttVDD-LICENSE.txt", "TailRemote-THIRD-PARTY.md"}
                expected.update(p.name for p in (ROOT / "docs/licenses").glob("*.txt"))
                if installers:
                    expected.update({"Cranibox installer.dmg"} | app_files)
                self.assertEqual({p.name for p in verified_assets(output)}, expected)
                for filename, os_name, _ in PLATFORMS.values():
                    self.assertEqual((output / filename).read_bytes(), (self.assets / filename).read_bytes())
                    if os.name != "nt" and os_name != "win32":
                        self.assertEqual((output / filename).stat().st_mode & 0o111, 0o111)
                builder.build(output, self.root / f"npm-{installers}", version="99.0.0-dev.42")
        # A tagged release packages the desktop apps straight from its own assets.
        plan = builder.build(self.root / "collected-True", self.root / "npm-apps", version="99.0.0-dev.42",
                             apps=self.root / "collected-True")
        self.assertEqual(plan[:len(DESKTOP_PLATFORMS)], [f"desktop-{target}" for target in DESKTOP_PLATFORMS])
        (artifacts / "cranibox-cli-windows" / "cranibox-windows-x86_64.exe").unlink()
        with self.assertRaisesRegex(ValueError, "Missing release asset.*cranibox-windows-x86_64.exe"):
            collector.collect(artifacts, self.root / "missing")
        self.assertFalse((self.root / "missing").exists())

    def test_npm_dist_tags_and_publication_order(self):
        for version, override, expected in (("99.0.0", None, "latest"),
                                            ("99.0.0-beta.1", None, "next"),
                                            ("99.0.0-dev.42", "dev", "dev")):
            with self.subTest(version=version):
                output = self.root / version
                plan = builder.build(self.assets, output, version=version)
                commands = []

                def run(command, **kwargs):
                    commands.append(command)
                    if command[1] == "pack":
                        name = Path(kwargs["cwd"]).name + ".tgz"
                        (output / name).write_bytes(b"packed data")
                        return subprocess.CompletedProcess(command, 0, packed(kwargs["cwd"], name))
                    return subprocess.CompletedProcess(command, 0)

                with patch.object(npm_publisher.subprocess, "run", side_effect=run), \
                        patch.object(npm_publisher, "existing_integrity", return_value=None):
                    npm_publisher.publish(output, dist_tag=override)
                publications = [command for command in commands if command[1] == "publish"]
                self.assertEqual([Path(command[2]).stem for command in publications], plan)
                self.assertEqual(len(publications), CLI_PACKAGES)
                for command in publications:
                    self.assertEqual(command[command.index("--tag") + 1], expected)
                    self.assertIn("--provenance", command)

    def test_npm_retry_verifies_identical_tarball_instead_of_overwriting(self):
        output = self.root / "npm"
        builder.build(self.assets, output, version="99.0.0-dev.42")
        commands = []

        def run(command, **kwargs):
            commands.append(command)
            name = Path(kwargs["cwd"]).name + ".tgz"
            (output / name).write_bytes(b"deterministic packed data")
            return subprocess.CompletedProcess(command, 0, packed(kwargs["cwd"], name))

        integrity = "sha512-" + base64.b64encode(hashlib.sha512(b"deterministic packed data").digest()).decode()
        with patch.object(npm_publisher.subprocess, "run", side_effect=run), patch.object(npm_publisher, "existing_integrity", return_value=integrity):
            npm_publisher.publish(output, dist_tag="dev")
        self.assertTrue(all(command[1] == "pack" for command in commands))
        with patch.object(npm_publisher.subprocess, "run", side_effect=run), patch.object(npm_publisher, "existing_integrity", return_value="sha512-different"):
            with self.assertRaisesRegex(ValueError, "different contents"):
                npm_publisher.publish(output, dist_tag="dev")

    def test_stage_publishes_directories_in_order_and_retry_skips(self):
        output = self.root / "npm"
        plan = builder.build(self.assets, output, version="99.0.0-dev.42")
        environment = self.fake_npm()
        summary = self.publish_with_fake(output, environment, dist_tag="dev")
        publications = [call for call in self.fake_calls() if call[:2] == ["stage", "publish"]]
        self.assertEqual([Path(call[2]).name for call in publications], plan)
        for call in publications:
            self.assertTrue(Path(call[2]).is_dir())
            self.assertEqual(call[call.index("--tag") + 1], "dev")
            self.assertEqual(call[call.index("--access") + 1], "public")
            self.assertIn("--ignore-scripts", call)
            self.assertIn("--provenance", call)
        self.assertIn("approve-staged.py --package-name @fliaping/cranibox --approve", summary)
        self.assertIn("https://www.npmjs.com/package/@fliaping/cranibox", summary)
        summary = self.publish_with_fake(output, environment, dist_tag="dev")
        self.assertEqual(len([call for call in self.fake_calls() if call[:2] == ["stage", "publish"]]), CLI_PACKAGES)
        self.assertIn("Already staged and verified", summary)
        self.assertIn("npm stage approve stage-cli --otp <OTP>", summary)

    def test_stage_skip_published_requires_identical_integrity(self):
        output = self.root / "npm"
        builder.build(self.assets, output, version="99.0.0-dev.42")
        environment = self.fake_npm()
        summary = self.publish_with_fake(output, environment, published=self.stage_fixtures()[0]["integrity"])
        self.assertTrue(all(call[0] == "pack" for call in self.fake_calls()))
        self.assertEqual(summary.count("Already published and verified"), CLI_PACKAGES)
        with self.assertRaisesRegex(ValueError, "different contents"):
            self.publish_with_fake(output, environment, published="sha512-different")

    def test_stage_rejects_conflicting_tag_or_contents(self):
        output = self.root / "npm"
        builder.build(self.assets, output, version="99.0.0-dev.42")
        for field, value, message in (("tag", "latest", "already staged with tag"),
                                      ("integrity", "sha512-different", "different contents")):
            with self.subTest(field=field):
                stages = self.stage_fixtures(cli_only=True)
                stages[0][field] = value
                environment = self.fake_npm({"stages": stages})
                with self.assertRaisesRegex(ValueError, message):
                    self.publish_with_fake(output, environment, dist_tag="dev")
                self.assertFalse(any(call[:2] == ["stage", "publish"] for call in self.fake_calls()))

    def test_stage_reads_view_for_missing_integrity_and_handles_wrapped_records(self):
        output = self.root / "npm"
        builder.build(self.assets, output, version="99.0.0-dev.42")
        stages = self.stage_fixtures(cli_only=True)
        lists = {stage["name"]: {"stages": [{"stageId": stage["id"],
                 "package": {"name": stage["name"], "version": stage["version"]}, "distTag": "dev"}]}
                 for stage in stages}
        views = {stage["id"]: {**stage, "integrity": None, "dist": {"integrity": stage["integrity"]}} for stage in stages}
        environment = self.fake_npm({"lists": lists, "views": views})
        self.publish_with_fake(output, environment, dist_tag="dev")
        self.assertEqual(len([call for call in self.fake_calls() if call[:2] == ["stage", "view"]]), CLI_PACKAGES)
        self.assertFalse(any(call[:2] == ["stage", "publish"] for call in self.fake_calls()))

    def test_stage_unknown_metadata_and_missing_integrity_fail_closed(self):
        output = self.root / "npm"
        builder.build(self.assets, output, version="99.0.0-dev.42")
        stage = self.stage_fixtures(cli_only=True)[0]
        for listing in ({"unexpected": []}, None, ["bad-record"], [{**stage, "integrity": None}]):
            with self.subTest(listing=listing):
                environment = self.fake_npm({"lists": {stage["name"]: listing},
                                             "views": {stage["id"]: {**stage, "integrity": None}}})
                with self.assertRaises(ValueError):
                    self.publish_with_fake(output, environment, dist_tag="dev")
                self.assertFalse(any(call[:2] == ["stage", "publish"] for call in self.fake_calls()))

    def test_stage_bootstraps_not_found_but_fails_on_auth_error(self):
        output = self.root / "npm"
        builder.build(self.assets, output, version="99.0.0-dev.42")
        environment = self.fake_npm({"list_error": "E404"})
        self.publish_with_fake(output, environment, dist_tag="dev")
        self.assertEqual(len([call for call in self.fake_calls() if call[:2] == ["stage", "publish"]]), CLI_PACKAGES)
        environment = self.fake_npm({"list_error": "E401"})
        with self.assertRaisesRegex(RuntimeError, "npm stage list failed"):
            self.publish_with_fake(output, environment, dist_tag="dev")
        self.assertFalse(any(call[:2] == ["stage", "publish"] for call in self.fake_calls()))

    def test_stage_dry_run_is_offline_and_uses_default_tags(self):
        for version, tag in (("99.0.0", "latest"), ("99.0.0-beta.1", "next")):
            with self.subTest(version=version):
                output = self.root / version
                builder.build(self.assets, output, version=version)
                environment = self.fake_npm()
                # Invoke the CLI as well to cover --mode argument parsing.
                result = subprocess.run([sys.executable, str(ROOT / "scripts/release/publish-npm.py"),
                                         "--directory", str(output), "--mode", "stage", "--dry-run"],
                                        env=environment, capture_output=True, text=True, timeout=10)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertIn("nothing staged", result.stdout)
                self.assertNotIn("--approve", result.stdout)
                self.assertFalse(any(call[:2] in (["stage", "list"], ["stage", "view"]) for call in self.fake_calls()))
                publications = [call for call in self.fake_calls() if call[:2] == ["stage", "publish"]]
                self.assertEqual(len(publications), CLI_PACKAGES)
                for call in publications:
                    self.assertIn("--dry-run", call)
                    self.assertIn("--offline", call)
                    self.assertNotIn("--provenance", call)
                    self.assertEqual(call[call.index("--tag") + 1], tag)

    def test_stage_partial_failure_writes_summary_with_exact_custom_package_name(self):
        name = "@example/tools-win32-x64"
        output = self.root / "npm"
        builder.build(self.assets, output, version="99.0.0-dev.42", package_name=name)
        stages = self.stage_fixtures(name, cli_only=True)[1:]
        stages[0]["tag"] = "next"
        environment = self.fake_npm({"stages": stages})
        summary_path = self.root / "summary.md"
        with patch.object(npm_publisher.os, "environ", {"GITHUB_STEP_SUMMARY": str(summary_path)}):
            with self.assertRaisesRegex(ValueError, "already staged with tag"):
                self.publish_with_fake(output, environment, dist_tag="dev")
        summary = summary_path.read_text()
        self.assertIn("stopped before completion", summary)
        self.assertIn(f"--package-name {name} --approve", summary)
        self.assertIn(f"{name}-darwin-arm64@99.0.0-dev.42: staged", summary)
        self.assertNotIn("No new stages", summary)

    def test_stage_different_version_does_not_skip_current_version(self):
        output = self.root / "npm"
        builder.build(self.assets, output, version="99.0.0-dev.42")
        stages = self.stage_fixtures(cli_only=True)
        for stage in stages:
            stage["version"] = "99.0.0-dev.41"
        environment = self.fake_npm({"stages": stages})
        self.publish_with_fake(output, environment, dist_tag="dev")
        self.assertEqual(len([call for call in self.fake_calls() if call[:2] == ["stage", "publish"]]), CLI_PACKAGES)

    def test_stage_of_another_version_without_integrity_does_not_block(self):
        # An approved or superseded stage may no longer report integrity in npm stage view.
        output = self.root / "npm"
        builder.build(self.assets, output, version="99.0.0-dev.42")
        old = {**self.stage_fixtures(cli_only=True)[0], "version": "99.0.0-dev.41", "integrity": None}
        unversioned = {**old, "id": "older-unversioned", "version": None}
        environment = self.fake_npm({"lists": {old["name"]: [old, unversioned]},
                                     "views": {old["id"]: old, unversioned["id"]: {**old, "id": unversioned["id"]}}})
        self.publish_with_fake(output, environment, dist_tag="dev")
        self.assertEqual(len([call for call in self.fake_calls() if call[:2] == ["stage", "publish"]]), CLI_PACKAGES)

    def test_approve_lists_only_expected_packages_without_action(self):
        stages = self.stage_fixtures()
        foreign = {**stages[0], "id": "unrelated", "name": "@other/package"}
        environment = self.fake_npm({"stages": stages + [foreign],
                                     "lists": {stages[0]["name"]: [stages[0], foreign]}})
        result = self.approve_with_fake(environment)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertNotIn("@other/package", result.stdout)
        self.assertEqual(len(self.fake_calls()), NPM_PACKAGES)
        self.assertTrue(all(call[:2] == ["stage", "list"] for call in self.fake_calls()))
        for stage in stages:
            self.assertIn(stage["id"], result.stdout)

    def test_approve_and_reject_all_with_custom_scope_and_redacted_otp(self):
        for action in ("approve", "reject"):
            with self.subTest(action=action):
                stages = self.stage_fixtures("@example/tools")
                environment = self.fake_npm({"stages": stages})
                environment["CRANIBOX_NPM_PACKAGE"] = "@example/tools"
                result = self.approve_with_fake(environment, f"--{action}", "--otp", "123456")
                self.assertEqual(result.returncode, 0, result.stderr)
                calls = self.fake_calls()
                self.assertEqual([call[2] for call in calls[:len(stages)]], [stage["name"] for stage in stages])
                self.assertEqual([call[2] for call in calls[len(stages):]], [stage["id"] for stage in stages])
                self.assertTrue(all(call[:2] == ["stage", action] for call in calls[len(stages):]))
                self.assertNotIn("123456", result.stdout + result.stderr + json.dumps(calls))

    def test_approve_without_otp_uses_browser_auth_after_listing_all_packages(self):
        stages = self.stage_fixtures()
        environment = self.fake_npm({"stages": stages})
        result = self.approve_with_fake(environment, "--approve")
        self.assertEqual(result.returncode, 0, result.stderr)
        calls = self.fake_calls()
        self.assertEqual(len(calls), NPM_PACKAGES * 2)
        self.assertTrue(all(call[:2] == ["stage", "list"] for call in calls[:NPM_PACKAGES]))
        for call in calls[NPM_PACKAGES:]:
            self.assertEqual(call[:2], ["stage", "approve"])
            self.assertEqual(call[call.index("--auth-type") + 1], "web")
            self.assertNotIn("--otp", call)

    def test_approve_only_the_requested_version(self):
        stages = self.stage_fixtures()
        stages[0] = {**stages[0], "version": "0.0.1"}
        environment = self.fake_npm({"stages": stages})
        result = self.approve_with_fake(environment, "--approve", "--version", stages[1]["version"])
        self.assertEqual(result.returncode, 0, result.stderr)
        approved = [call[2] for call in self.fake_calls() if call[:2] == ["stage", "approve"]]
        self.assertNotIn(stages[0]["id"], approved)
        self.assertEqual(len(approved), len(stages) - 1)

    def test_approve_failure_does_not_leak_otp_from_child_output(self):
        environment = self.fake_npm({"stages": self.stage_fixtures(), "fail_action": True})
        result = self.approve_with_fake(environment, "--approve", "--otp", "123456")
        self.assertEqual(result.returncode, 1)
        self.assertIn("remaining stages", result.stderr)
        self.assertNotIn("123456", result.stdout + result.stderr)
        self.assertEqual(len(self.fake_calls()), NPM_PACKAGES + 1)

    def test_approve_rejects_unverifiable_identity_before_any_action(self):
        stage = self.stage_fixtures()[0]
        for detail in ({**stage, "name": "@other/package"}, {**stage, "id": "another-stage"}):
            with self.subTest(detail=detail):
                environment = self.fake_npm({"lists": {stage["name"]: [{"id": stage["id"]}]},
                                             "views": {stage["id"]: detail}})
                result = self.approve_with_fake(environment, "--approve", "--otp", "123456")
                self.assertEqual(result.returncode, 1)
                self.assertFalse(any(call[:2] == ["stage", "approve"] for call in self.fake_calls()))
                self.assertNotIn("123456", result.stdout + result.stderr)

    def test_approve_empty_list_needs_no_otp_and_actions_are_exclusive(self):
        environment = self.fake_npm()
        result = self.approve_with_fake(environment, "--approve")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("No staged", result.stdout)
        result = self.approve_with_fake(environment, "--approve", "--reject")
        self.assertEqual(result.returncode, 2)

    @unittest.skipUnless(shutil.which("npm"), "requires npm")
    def test_real_npm_dry_run_is_offline_and_reproducible_after_artifact_download(self):
        output = self.root / "npm"
        plan = builder.build(self.assets, output, version="99.0.0-dev.42")
        env = self.npm_environment()
        command = [sys.executable, str(ROOT / "scripts/release/publish-npm.py"), "--directory", str(output), "--dist-tag", "dev", "--dry-run"]
        for attempt in range(2):
            if attempt:
                for entry in plan:
                    for file in (output / entry / "bin").iterdir():
                        file.chmod(0o644)
            result = subprocess.run(command, env=env, capture_output=True, text=True, timeout=60)
            self.assertEqual(result.returncode, 0, result.stderr)
            digests = {file.name: sha256(file) for file in output.glob("*.tgz")}
            self.assertEqual(len(digests), CLI_PACKAGES)
            if attempt == 0:
                original = digests
            else:
                self.assertEqual(original, digests)
        for archive in output.glob("*.tgz"):
            with tarfile.open(archive) as package:
                self.assertIn("package/LICENSE", package.getnames())
                self.assertIn("package/licenses/MttVDD-LICENSE.txt", package.getnames())
                self.assertTrue(any(name.startswith("package/licenses/") for name in package.getnames()))
                for member in package.getmembers():
                    if member.name.startswith("package/bin/") and member.isfile():
                        self.assertEqual(member.mode & 0o111, 0o111)

    # The fixture installs the linux-x64-gnu package, which npm refuses on other CPUs.
    @unittest.skipUnless(sys.platform == "linux" and os.uname().machine == "x86_64" and shutil.which("npm") and shutil.which("node"),
                         "requires x86_64 Linux, Node and npm")
    def test_npm_install_without_scripts_or_external_downloads_and_stdio_signals(self):
        output = self.root / "npm"
        plan = builder.build(self.assets, output, self.tag)
        # Replace only the test executable with a small process fixture. Native
        # architecture validation was exercised by build() above.
        binary = output / "cli-linux-x64-gnu/bin/cranibox"
        binary.write_text('''#!/usr/bin/env node
const fs = require('node:fs');
if (process.argv[2] === '--wait') {
  process.on('SIGTERM', () => process.exit(42));
  console.log('READY'); setInterval(() => {}, 1000);
} else if (process.argv[2] === '--exit') {
  process.exit(7);
} else {
  console.log(JSON.stringify({args: process.argv.slice(2), input: fs.readFileSync(0, 'utf8')}));
}
''')
        environment = self.npm_environment()
        tarballs = {}
        for entry in plan:
            package = output / entry
            # Simulate Actions losing permissions and verify the publisher restores them.
            for file in (package / "bin").iterdir():
                file.chmod(0o755)
            result = subprocess.run(["npm", "pack", "--json", "--ignore-scripts", "--pack-destination", str(output)],
                                    cwd=package, env=environment, text=True, capture_output=True, check=True)
            packed = json.loads(result.stdout)
            packed = (list(packed.values()) if isinstance(packed, dict) else packed)[0]  # npm 12 keys by name
            manifest = json.loads((package / "package.json").read_text())
            tarballs[manifest["name"]] = output / packed["filename"]

        # Install the local native and entry archives together. --offline also
        # prevents registry lookups for the other platforms' optional packages.
        prefix = self.root / "installed"
        result = subprocess.run(["npm", "install", "--prefix", str(prefix), "--ignore-scripts", "--include=optional", "--no-audit", "--no-fund", "--offline",
                                 str(tarballs["@fliaping/cranibox-linux-x64-gnu"]), str(tarballs["@fliaping/cranibox"])],
                                env=environment, text=True, capture_output=True, timeout=60)
        self.assertEqual(result.returncode, 0, result.stderr)
        command = prefix / "node_modules/.bin/cranibox"
        result = subprocess.run([str(command), "argument with spaces", "中文"], input="MCP input\n", capture_output=True, text=True, timeout=10)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(json.loads(result.stdout), {"args": ["argument with spaces", "中文"], "input": "MCP input\n"})
        self.assertEqual(subprocess.run([str(command), "--exit"], timeout=10).returncode, 7)
        with subprocess.Popen([str(command), "--wait"], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True) as process:
            try:
                self.assertEqual(process.stdout.readline().strip(), "READY")
                process.send_signal(signal.SIGTERM)
                self.assertEqual(process.wait(timeout=10), 42)
            finally:
                if process.poll() is None:
                    process.kill()
        native = prefix / "node_modules/@fliaping/cranibox-linux-x64-gnu/package.json"
        data = json.loads(native.read_text())
        data["version"] = "0.0.0"
        native.write_text(json.dumps(data))
        result = subprocess.run([str(command), "--help"], capture_output=True, text=True, timeout=10)
        self.assertEqual(result.returncode, 1)
        self.assertIn("Version mismatch", result.stderr)
        shutil.rmtree(native.parent)
        result = subprocess.run([str(command)], capture_output=True, text=True, timeout=10)
        self.assertEqual(result.returncode, 1)
        self.assertIn("--include=optional", result.stderr)


class BuildVersion(unittest.TestCase):
    """Dev binaries report the version they are published as, not the last release's."""

    def test_tags_build_their_version_and_everything_else_the_dev_version(self):
        self.assertEqual(build_version("refs/tags/v1.3.0", "v1.3.0", "7", "1.2.1"), "1.3.0")
        self.assertEqual(build_version("refs/tags/v1.3.0-beta.2", "v1.3.0-beta.2", "7", "1.2.1"), "1.3.0-beta.2")
        self.assertEqual(build_version("refs/heads/main", "main", "357", "1.2.1"), "1.2.2-dev.357")
        self.assertEqual(build_version("refs/pull/57/merge", "57/merge", "12", "1.2.1"), "1.2.2-dev.12")
        with self.assertRaises(ValueError):
            build_version("refs/tags/v1.3", "v1.3", "7", "1.2.1")

    def test_script_prints_the_ci_version(self):
        source = __import__("tomllib").loads((ROOT / "crates/cranibox/Cargo.toml").read_text())["package"]["version"]
        env = {**os.environ, "GITHUB_REF": "refs/heads/main", "GITHUB_REF_NAME": "main", "GITHUB_RUN_NUMBER": "42"}
        result = subprocess.run([sys.executable, str(ROOT / "scripts/release/build-version.py")],
                                capture_output=True, text=True, env=env, check=True)
        self.assertEqual(result.stdout.strip(), dev_version(source, "42"))

    def test_ci_stamps_and_checks_every_cli_and_desktop_build(self):
        workflow = (ROOT / ".github/workflows/rust-runtime.yml").read_text()
        # cli matrix, Linux arm64, desktop, android, and the release/dev version all use one helper.
        invocations = [line for line in workflow.splitlines()
                       if "$(python scripts/release/build-version.py)" in line
                       or "$(python3 scripts/release/build-version.py)" in line]
        self.assertEqual(len(invocations), 5)
        self.assertNotIn("from release_common import dev_version", workflow)
        self.assertIn('= "cranibox $CRANIBOX_BUILD_VERSION"', workflow)
        self.assertEqual(workflow.count('"cranibox $CRANIBOX_BUILD_VERSION"'), 3)
        self.assertNotIn("tauri.conf.json').version", workflow)
        for main in ("crates/cranibox/src/main.rs", "apps/node-desktop/src-tauri/src/main.rs"):
            text = (ROOT / main).read_text()
            self.assertIn('option_env!("CRANIBOX_BUILD_VERSION")', text, main)
            # The command line reports the stamped version, never the bare Cargo one.
            self.assertNotIn('run_program(args, env!("CARGO_PKG_VERSION"))', text, main)
            self.assertNotIn('env!("CARGO_PKG_VERSION"),\n            ));', text, main)


if __name__ == "__main__":
    unittest.main()
