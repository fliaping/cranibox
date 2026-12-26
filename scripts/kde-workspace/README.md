# CraniBox on an agent-workspace KDE desktop

Run a native CraniBox node alongside the legacy workspace supervisor. The target uses /config as the Plasma user's home, a persistent user service manager, KDE Plasma 6 Wayland, xdg-desktop-portal-kde, PipeWire and WirePlumber. The existing Selkies connection remains available for initial consent and recovery.

Build on a matching Ubuntu image with Cargo, a C compiler, CMake, pkg-config, libssl-dev, libdrm-dev, libwayland-dev, wayland-protocols, libpipewire-0.3-dev, libsystemd-dev, libei-dev and libpam0g-dev. Use a clean build directory after changing system libraries. The build can silently select the Selkies fallback when headers are missing.

```sh
cargo build --locked --profile release-fast -p cranibox
grep '^cargo:rustc-cfg=has_tailremote' target/release-fast/build/cranibox-desktop-*/output
```

Check for both has_tailremote_native and has_tailremote_portal. Copy the executable, addons/control-center/favicon.png and the files in this directory to /config/opt/cranibox-tailremote. Run the following inside the workspace as the desktop user.

```sh
cd /config/opt/cranibox-tailremote
chmod 700 cranibox cranibox-kde
install -d -m 700 ~/.config/cranibox-tailremote
install -Dm600 cranibox-tailremote.service ~/.config/systemd/user/cranibox-tailremote.service
install -Dm600 cranibox-tailremote.desktop ~/.local/share/applications/cranibox-tailremote.desktop
systemctl --user daemon-reload
systemctl --user enable cranibox-tailremote.service
systemctl --user start cranibox-tailremote.service
python3 check.py --enable
```

Wait for Plasma before checking. Subsequent checks use python3 check.py without --enable to respect disabled sharing. The probe checks the authenticated viewer and its status API. It does not request a screen stream. The new control panel uses loopback port 9081 and its own pairing identity. Keep both the panel and the embedded host on loopback.

Open **CraniBox (TailRemote)** in the KDE applications menu, pair the intended client and connect to the desktop. Approve the KDE sharing prompt in the original Selkies session. Verify decoded frames at the client. A successful WebRTC connection alone does not imply that KDE has granted capture access.

To roll back, stop and disable cranibox-tailremote.service with systemctl --user, then remove its service and menu entries. Keep ~/.config/cranibox-tailremote for later reuse. Leave the original workspace binary and ~/.config/cranibox untouched.
