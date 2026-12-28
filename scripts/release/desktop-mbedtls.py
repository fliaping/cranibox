"""Build pinned static mbedTLS libraries for the macOS and Windows TailRemote hosts."""
import hashlib
import os
from pathlib import Path
import subprocess
import sys
import tarfile
import tempfile
import urllib.request

VERSION = "3.6.8"
SHA256 = "bc54b818e87f49c0b3281dd85d24adaede0e63b4e822e3fbd49c005a38b9595b"


def build(root):
    name = f"mbedtls-{VERSION}"
    archive = root / f"{name}.tar.bz2"
    url = f"https://github.com/Mbed-TLS/mbedtls/releases/download/{name}/{archive.name}"
    urllib.request.urlretrieve(url, archive)
    if hashlib.sha256(archive.read_bytes()).hexdigest() != SHA256:
        raise RuntimeError("Unexpected mbedTLS archive checksum")
    with tarfile.open(archive) as package:
        package.extractall(root, filter="data")
    # The default mbedTLS configuration omits the SRTP negotiation used by WebRTC.
    subprocess.run([sys.executable, "scripts/config.py", "set", "MBEDTLS_SSL_DTLS_SRTP"],
                   cwd=root / name, check=True)
    build_dir = root / "build"
    prefix = root / "install"
    if sys.platform == "darwin":
        target = ["-DCMAKE_OSX_DEPLOYMENT_TARGET=13.0", "-DCMAKE_BUILD_TYPE=Release"]
    else:
        target = ["-A", "x64"]
    subprocess.run([
        "cmake", "-S", root / name, "-B", build_dir, *target,
        "-DENABLE_TESTING=OFF", "-DENABLE_PROGRAMS=OFF", "-DUSE_SHARED_MBEDTLS_LIBRARY=OFF",
        "-DUSE_STATIC_MBEDTLS_LIBRARY=ON", "-DCMAKE_INSTALL_LIBDIR=lib",
        f"-DCMAKE_INSTALL_PREFIX={prefix}",
    ], check=True)
    subprocess.run(["cmake", "--build", build_dir, "--config", "Release", "--parallel"], check=True)
    subprocess.run(["cmake", "--install", build_dir, "--config", "Release"], check=True)
    for lib in ("mbedtls", "mbedx509", "mbedcrypto"):
        filename = f"lib{lib}.a" if sys.platform == "darwin" else f"{lib}.lib"
        if not (prefix / "lib" / filename).is_file():
            raise RuntimeError(f"Missing static library {lib}")
    return prefix


if __name__ == "__main__":
    prefix = build(Path(tempfile.mkdtemp(prefix="cb-mbedtls-")))
    if "GITHUB_ENV" in os.environ:
        with open(os.environ["GITHUB_ENV"], "a", encoding="utf-8") as env:
            print(f"TAILRTC_MBEDTLS_PREFIX={prefix}", file=env)
    print(prefix)
