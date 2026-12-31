#!/usr/bin/env python3
"""3-way upstream sync helper for vendored TailRemote sources.

Uses `git merge-file` (base = recorded upstream commit in UPSTREAM.md,
ours = current crates/cranibox-desktop/vendor/tailremote, theirs = target upstream ref)
so CraniBox customizations (embedded bridges, privacy screen, window scheduler, etc.)
are preserved automatically and only real line-level overlaps are flagged for resolution.

Usage:
  python3 scripts/sync-tailremote.py --upstream target/upstream-tailremote --base v2.5.1 --target v2.6.0 --dry-run
  python3 scripts/sync-tailremote.py --upstream target/upstream-tailremote --base v2.5.1 --target v2.6.0 --apply
"""

from __future__ import annotations

import argparse
import os
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
VENDOR = ROOT / "crates/cranibox-desktop/vendor/tailremote"

# Upstream paths (relative to upstream repo root) that CraniBox embeds.
INCLUDE_PREFIXES = (
    "LICENSE",
    "THIRD_PARTY_LICENSES.md",
    "shared/",
    "tailrtc/CMakeLists.txt",
    "tailrtc/include/",
    "tailrtc/src/",
    "tailvision/CMakeLists.txt",
    "tailvision/include/",
    "tailvision/src/",
    "web/",
    "macos/Package.swift",
    "macos/Sources/CTailRTC/",
    "macos/Sources/CTailVision/",
    "macos/Sources/VirtualDisplay/",
    "macos/Sources/TailRemote/",
    "windows/CMakeLists.txt",
    "windows/host/",
    "linux/CMakeLists.txt",
    "linux/include/",
    "linux/protocols/",
    "linux/src/",
)

# Standalone TailRemote app UI, updater, and CLI-only files excluded from CraniBox.
EXCLUDE_EXACT = {
    "macos/Sources/TailRemote/App.swift",
    "macos/Sources/TailRemote/CLI.swift",
    "macos/Sources/TailRemote/Updater.swift",
    "macos/Sources/TailRemote/AITroubleshoot.swift",
    "macos/Sources/TailRemote/NonModalAlert.swift",
    "macos/Sources/TailRemote/PeerDiscovery.swift",
    "macos/Sources/TailRemote/DirectNetworkBonjour.swift",
    "macos/Sources/TailRemote/Direct/DirectApproval.swift",
    "macos/Sources/TailRemote/Direct/DirectStrings.swift",
    "macos/Sources/TailRemote/TailnetRecoveryController.swift",
    "linux/src/tr_main.c",
}

EXCLUDE_PREFIXES = (
    "macos/Sources/TailRemote/UI/",
    "linux/src/panel/",
    "linux/src/updater/",
    "tailvision/tests/",
)


def map_upstream_to_vendor(rel: str) -> str:
    if rel.startswith("macos/Sources/TailRemote/"):
        return "macos/Sources/TailRemoteHost/" + rel[len("macos/Sources/TailRemote/") :]
    return rel


def is_included(rel: str) -> bool:
    if rel in EXCLUDE_EXACT:
        return False
    if any(rel.startswith(p) for p in EXCLUDE_PREFIXES):
        return False
    return any(rel == p or rel.startswith(p) for p in INCLUDE_PREFIXES)


def git_ls(repo: Path, ref: str) -> set[str]:
    out = subprocess.check_output(
        ["git", "-C", str(repo), "ls-tree", "-r", "--name-only", ref], text=True
    )
    return {line for line in out.splitlines() if is_included(line)}


def git_blob(repo: Path, ref: str, rel: str) -> bytes:
    return subprocess.check_output(["git", "-C", str(repo), "show", f"{ref}:{rel}"])


def is_binary(data: bytes) -> bool:
    return b"\x00" in data[:8192]


def merge_3way(base: bytes, ours: bytes, theirs: bytes, label_ours: str, label_base: str, label_theirs: str) -> tuple[bytes, bool]:
    """Returns (merged_bytes, has_conflict)."""
    if ours == theirs:
        return ours, False
    if ours == base:
        return theirs, False
    if theirs == base:
        return ours, False
    if is_binary(base) or is_binary(ours) or is_binary(theirs):
        return theirs, True

    with tempfile.TemporaryDirectory() as td:
        p_ours = Path(td) / "ours"
        p_base = Path(td) / "base"
        p_theirs = Path(td) / "theirs"
        p_ours.write_bytes(ours)
        p_base.write_bytes(base)
        p_theirs.write_bytes(theirs)
        proc = subprocess.run(
            [
                "git",
                "merge-file",
                "-p",
                "-L",
                label_ours,
                "-L",
                label_base,
                "-L",
                label_theirs,
                str(p_ours),
                str(p_base),
                str(p_theirs),
            ],
            capture_output=True,
        )
        if proc.returncode not in (0, 1):
            # git merge-file returns >0 equal to number of conflicts (capped at 127)
            if proc.returncode < 0:
                raise RuntimeError(f"git merge-file failed: {proc.stderr.decode('utf-8', 'replace')}")
        return proc.stdout, proc.returncode != 0


def main() -> int:
    parser = argparse.ArgumentParser(description="3-way sync vendored TailRemote sources.")
    parser.add_argument("--upstream", required=True, type=Path, help="Path to local TailRemote git clone")
    parser.add_argument("--base", required=True, help="Current vendored upstream ref (e.g. v2.5.1)")
    parser.add_argument("--target", required=True, help="Target upstream ref (e.g. v2.6.0)")
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--dry-run", action="store_true", help="Report actions without modifying files")
    mode.add_argument("--apply", action="store_true", help="Apply 3-way merge to vendor/tailremote")
    args = parser.parse_args()

    upstream = args.upstream.resolve()
    base_files = git_ls(upstream, args.base)
    target_files = git_ls(upstream, args.target)

    # Also track files already present in vendor that were excluded from upstream base
    stats = {
        "unchanged": [],
        "fast_forward": [],
        "added": [],
        "auto_merged": [],
        "conflicts": [],
        "deleted_upstream": [],
        "skipped_missing_locally": [],
    }

    all_upstream = sorted(base_files | target_files)
    for rel in all_upstream:
        vrel = map_upstream_to_vendor(rel)
        vpath = VENDOR / vrel
        in_base = rel in base_files
        in_target = rel in target_files
        in_vendor = vpath.is_file()

        if in_target and not in_base:
            # Brand new file in target upstream
            theirs = git_blob(upstream, args.target, rel)
            if not in_vendor:
                stats["added"].append(vrel)
                if args.apply:
                    vpath.parent.mkdir(parents=True, exist_ok=True)
                    vpath.write_bytes(theirs)
            else:
                ours = vpath.read_bytes()
                if ours == theirs:
                    stats["unchanged"].append(vrel)
                else:
                    merged, conflict = merge_3way(b"", ours, theirs, "CraniBox", args.base, args.target)
                    stats["conflicts" if conflict else "auto_merged"].append(vrel)
                    if args.apply:
                        vpath.write_bytes(merged)
            continue

        if in_base and not in_target:
            if in_vendor:
                base_b = git_blob(upstream, args.base, rel)
                ours_b = vpath.read_bytes()
                if ours_b == base_b:
                    stats["deleted_upstream"].append(vrel)
                    if args.apply:
                        vpath.unlink()
                else:
                    stats["conflicts"].append(f"{vrel} (deleted upstream, modified locally)")
            continue

        # In both base and target
        base_b = git_blob(upstream, args.base, rel)
        theirs_b = git_blob(upstream, args.target, rel)
        if not in_vendor:
            # Previously intentionally omitted from CraniBox vendor subset (e.g. standalone Linux files)
            stats["skipped_missing_locally"].append(vrel)
            continue

        ours_b = vpath.read_bytes()
        if theirs_b == base_b:
            stats["unchanged"].append(vrel)
            continue
        if ours_b == theirs_b:
            stats["unchanged"].append(vrel)
            continue
        if ours_b == base_b:
            stats["fast_forward"].append(vrel)
            if args.apply:
                vpath.write_bytes(theirs_b)
            continue

        merged, conflict = merge_3way(base_b, ours_b, theirs_b, "CraniBox", args.base, args.target)
        if conflict:
            stats["conflicts"].append(vrel)
        else:
            stats["auto_merged"].append(vrel)
        if args.apply:
            vpath.write_bytes(merged)

    print(f"=== TailRemote 3-way sync ({args.base} -> {args.target}) [{'APPLY' if args.apply else 'DRY-RUN'}] ===")
    for key in ("added", "fast_forward", "auto_merged", "deleted_upstream", "conflicts", "skipped_missing_locally", "unchanged"):
        print(f"  {key:24s}: {len(stats[key])}")

    if stats["added"]:
        print("\nAdded files:")
        for f in stats["added"]:
            print("  +", f)
    if stats["auto_merged"]:
        print("\nCleanly auto-merged (both modified, 0 conflicts):")
        for f in stats["auto_merged"]:
            print("  M", f)
    if stats["conflicts"]:
        print("\nCONFLICTS requiring manual resolution:")
        for f in stats["conflicts"]:
            print("  !", f)
    if stats["deleted_upstream"]:
        print("\nDeleted upstream (unmodified locally):")
        for f in stats["deleted_upstream"]:
            print("  -", f)

    return 2 if stats["conflicts"] else 0


if __name__ == "__main__":
    sys.exit(main())
