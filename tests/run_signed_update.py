"""Build a test-only CLI after the pristine release artifact has been uploaded."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
KEYS = ROOT / "crates/workspace-node/src/update/release-keys.json"


def main():
    with tempfile.TemporaryDirectory() as temporary:
        key = Path(temporary) / "test.pem"
        public = subprocess.check_output(["node", ROOT / "scripts/release/direct.mjs", "init"],
                                         env={**os.environ, "CRANIBOX_RELEASE_KEY_FILE": str(key)}, text=True).strip()
        original = KEYS.read_bytes()
        test_keys = {**json.loads(original), "distribution": [public]}
        binary = ROOT / "target/release" / ("cranibox.exe" if os.name == "nt" else "cranibox")
        isolated = binary.with_name(binary.name + ".signed-update-test")
        if binary.exists():
            if isolated.exists():
                raise FileExistsError(isolated)
            binary.rename(isolated)
        try:
            KEYS.write_text(json.dumps(test_keys))
            subprocess.run(["cargo", "build", "--release", "--locked", "-p", "cranibox", "--features", "managed"],
                           cwd=ROOT, check=True)
            if sys.platform == "darwin":
                # Intel linkers do not add the ad-hoc signature that arm64 gets by default.
                subprocess.run(["codesign", "--force", "--sign", "-", binary], check=True)
                subprocess.run(["codesign", "--verify", "--strict", binary], check=True)
            subprocess.run([sys.executable, "-m", "unittest", "tests.test_runtime_update", "-v"], cwd=ROOT,
                           env={**os.environ, "CRANIBOX_BIN": str(binary), "CRANIBOX_TEST_SIGNING_KEY_FILE": str(key)},
                           check=True)
        finally:
            KEYS.write_bytes(original)
            binary.unlink(missing_ok=True)
            if isolated.exists():
                isolated.rename(binary)


if __name__ == "__main__":
    main()
