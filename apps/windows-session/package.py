"""Package the optional x64 SCM helper independently of the user-mode installer."""
import hashlib
from pathlib import Path
import re
import sys
import zipfile

here = Path(__file__).resolve().parent
version = sys.argv[1]
if not re.fullmatch(r"[0-9]+\.[0-9]+\.[0-9]+(?:-[a-zA-Z0-9.-]+)?", version):
    raise SystemExit("Invalid release version")
binary = Path("target/x86_64-pc-windows-msvc/release/cranibox-session.exe").read_bytes()
if binary[:2] != b"MZ":
    raise SystemExit("Expected a Windows binary")
script = (here / "SessionService.ps1").read_text().replace(
    "@@SESSION_SHA256@@", hashlib.sha256(binary).hexdigest()
)
archive = Path("target") / f"Cranibox_Session_{version}_x64.zip"
with zipfile.ZipFile(archive, "w", zipfile.ZIP_DEFLATED) as z:
    z.writestr("cranibox-session.exe", binary)
    z.writestr("SessionService.ps1", script.encode("utf-8-sig"))
    z.write(here / "README.md", "README.md")
print(archive, hashlib.sha256(archive.read_bytes()).hexdigest())
