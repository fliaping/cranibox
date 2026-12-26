#!/bin/bash
# Build a local macOS release and check the actual app shipped in the DMG.
set -euo pipefail
cd "$(dirname "$0")/.."
version=${1:?Usage: npm run package:macos -- 1.2.2-dev.364}
[[ "$version" =~ ^[0-9]+\.[0-9]+\.[0-9]+(-[a-zA-Z0-9.-]+)?$ ]] || exit 2
cert="$HOME/Library/Application Support/CraniboxSigning/Cranibox.cer"
[[ -f "$cert" ]] || { echo "Missing pinned certificate: $cert" >&2; exit 1; }
identity=$(shasum -a 1 "$cert" | awk '{print toupper($1)}')
if ! security find-identity -v -p codesigning | grep -F " $identity \"Cranibox Local Signing\"" >/dev/null; then
  echo "The pinned Cranibox signing identity must be available in Keychain." >&2
  exit 1
fi
export APPLE_SIGNING_IDENTITY="$identity" CRANIBOX_BUILD_VERSION="$version"
npm run tauri -- build --features desktop --bundles app,dmg --config "{\"version\":\"$version\"}" -- --profile release-fast --locked

bundle="../../target/release-fast/bundle"
case "$(uname -m)" in
  arm64) arch=aarch64 ;;
  x86_64) arch=x64 ;;
  *) exit 2 ;;
esac
dmg="$bundle/dmg/Cranibox_${version}_${arch}.dmg"
# As in the release workflow, distribute a signed app in an unsigned container.
if codesign -dv "$dmg" 2>/dev/null; then
  hdiutil convert "$dmg" -format UDZO -imagekey zlib-level=9 -o "$dmg.unsigned.dmg" >/dev/null
  mv "$dmg.unsigned.dmg" "$dmg"
fi
if codesign -dv "$dmg" 2>/dev/null; then echo "Unexpected DMG signature" >&2; exit 1; fi
hdiutil verify "$dmg" >/dev/null
mount=$(mktemp -d)
hdiutil attach -nobrowse -readonly -mountpoint "$mount" "$dmg" >/dev/null
trap 'hdiutil detach "$mount" >/dev/null; rmdir "$mount"' EXIT
app="$mount/Cranibox.app"
codesign --verify --deep --strict -R="identifier \"com.cranibox.node\" and certificate leaf = H\"$identity\"" "$app"
codesign -dr - "$app"
test "$("$app/Contents/MacOS/cranibox" --version)" = "cranibox $version"
cmp "$app/Contents/MacOS/cranibox" "$bundle/macos/Cranibox.app/Contents/MacOS/cranibox"
# Tauri clears bundle/dmg on the next build.
mkdir -p ../../target/signed
cp -p "$dmg" ../../target/signed/
shasum -a 256 "../../target/signed/$(basename "$dmg")"
