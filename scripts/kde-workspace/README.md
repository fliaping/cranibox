# CraniBox on an agent-workspace KDE desktop

Run a native CraniBox node alongside the legacy workspace supervisor. The target uses /config as the Plasma user's home, a persistent user service manager, KDE Plasma 6 Wayland, xdg-desktop-portal-kde, PipeWire and WirePlumber. The existing Selkies connection remains available for initial consent and recovery.

Build on a matching Ubuntu image with Cargo, a C compiler, CMake, pkg-config, libssl-dev, libdrm-dev, libwayland-dev, wayland-protocols, libpipewire-0.3-dev, libsystemd-dev, libei-dev and libpam0g-dev. Use a clean build directory after changing system libraries. The build can silently select the Selkies fallback when headers are missing.

```sh
cargo build --locked --profile release-fast -p cranibox --features managed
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

The service starts through the managed launcher. Check `cranibox --config ~/.config/cranibox-tailremote/settings.json update check` for a confirmed runtime. To delegate online updates, enable Remote updates for the verified controller in its individual access settings. Approve each installation on the target.

Open **CraniBox (TailRemote)** in the KDE applications menu, pair the intended client and connect to the desktop. Approve the KDE sharing prompt in the original Selkies session. Verify decoded frames at the client. A successful WebRTC connection alone does not imply that KDE has granted capture access.

To roll back, stop and disable cranibox-tailremote.service with systemctl --user, then remove its service and menu entries. Keep ~/.config/cranibox-tailremote for later reuse. Leave the original workspace binary and ~/.config/cranibox untouched.

## Optional dedicated KWin VirtualBackend

Use this mode for a private, single-user Webtop container. It runs a second Plasma session for CraniBox. Selkies continues to show the original desktop. Both sessions share the Unix user and home directory, so this is not a security boundary. The second Plasma has separate XDG settings, state, cache, runtime, D-Bus and PipeWire. On a container without systemd the launcher copies the existing Webtop Autolock=false setting on first use if present. Use the normal authenticated gateway and paired CraniBox clients. Do not publish the embedded HTTP port.

Tested with KWin, Plasma and the KDE Portal 6.8.4, Xwayland, xrandr, Python 3, util-linux, qdbus6 and busctl. The scripts prefer the optional Webtop runtime under ~/opt/webtop-kde/6.8.4/bin. The package does not include KDE. Check that kwin_wayland supports --virtual, --xwayland-init-display and --xwayland-initfd. Reserve displays :82 and :83 for this service. Webtop uses :1 without an X lock, so both KWin listener sockets must be explicit.

Before enabling, finish normal KDE Portal consent for capture and remote input in the original desktop. If using an extra display, approve that source too. The independent session needs valid restore permissions. If a new approval is required, return to the original desktop with the rollback steps below. Never edit the permission store.

Run as the Plasma user after installing the files above. Close any open CraniBox viewer first.

~~~sh
cd /config/opt/cranibox-tailremote
chmod 700 virtual-kde virtual-xwayland cranibox-kde
install -Dm600 cranibox-virtual-kde.service ~/.config/systemd/user/cranibox-virtual-kde.service
systemctl --user daemon-reload
systemctl --user enable cranibox-virtual-kde.service
systemctl --user start cranibox-virtual-kde.service
touch use-virtual-kde
systemctl --user restart cranibox-tailremote.service
~~~

After startup, run ./virtual-kde xrandr --listmonitors and python3 check.py. The primary output Virtual-0 is persistent for the lifetime of this Plasma session. The viewer requests its size in even CSS pixels when a single client connects. After the window size settles for 650 ms, the sole viewer resizes the active PipeWire stream on the existing WebRTC connection. The KWin backend repeats the last frame at low frequency on an idle desktop so the viewer can detect an interrupted stream. An additional VIRTUAL-1 is managed by the Portal and can be removed in the display menu. Automatic codec selection prefers H.264 to avoid AMD HEVC padding. Verify the decoded video dimensions and pointer coordinates near each corner and the center, including after returning from VIRTUAL-1. The log is ~/.local/state/cranibox-virtual/session.log.

To switch back to Selkies, save work in the virtual desktop before stopping its service. The node configuration and pairing remain in place.

~~~sh
cd /config/opt/cranibox-tailremote
systemctl --user stop cranibox-tailremote.service
mv use-virtual-kde use-virtual-kde.disabled
systemctl --user stop cranibox-virtual-kde.service
systemctl --user disable cranibox-virtual-kde.service
systemctl --user start cranibox-tailremote.service
~~~
