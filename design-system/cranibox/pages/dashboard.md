# 脑壳 CraniBox · Control center

Use the desktop app’s green three-cube mark in the sidebar, on the startup
screen and at the center of the network map. The center opens the local
device. Each surrounding node opens a real peer. A user should be
able to answer three questions from Home.

- Which devices can I reach?
- Where will my agent run?
- Does anything need my approval?

## Navigation

| Surface | Primary job | Behavior |
| --- | --- | --- |
| Home | See reachability and start work | Keep the current device centered, show up to four peers with online devices first, and link to the full map. |
| Devices | Find a machine or pair one | Search names, system versions or identifiers. Filter to online devices. Keep access direction visible when pairing. |
| Agents | Configure local tools or prepare a remote launch | Distinguish installed, MCP configured and unverified remote availability. Confirm local configuration changes. |
| Sessions | Resume work on a selected machine | List persistent terminal sessions on demand. Mark ended sessions and allow resuming running ones. |
| Inbox | Act on pending requests | Show a count for this device and paired approvers. Link directly to review. |
| Settings | Manage sharing, identity and connections | Keep stable controls available even after setup prompts disappear. |

Use ⌘K or Ctrl K for search and actions. Leave these keys to the shell while
focus is in the terminal. Collapse navigation to a keyboard-accessible drawer
at 860px. Allow wrapping within cards and keep actions visible on small screens.

## Interaction rules

1. A quick terminal action can reconnect to a running session. **New session**
   always creates a fresh terminal. Show the device before the agent and clear
   the directory when the target changes. Only prepare known commands. The
   user reviews the draft in the terminal and presses Enter to run it.
2. Check the chosen machine's connection and shared capabilities. Only local
   detection establishes which agent binaries are installed. Remote choices
   remain clearly marked as unverified until the remote API reports them.
3. Inviting and joining are separate paths. Explain who gains access and
   retain the short code check on both devices.
4. Ask for each missing macOS permission independently. Remove the prompt as
   soon as permission is granted. Explain pending restarts without requesting
   the same permission again.
5. A solid connection and a text label indicate an online peer. Use a dashed
   line and a text label for offline peers. Hide animation for reduced motion.
   Keep the full device list accessible independently of the diagram.

## Visual language

Use system fonts with local Chinese fallbacks. Reserve monospace for commands,
identifiers and paths. Use emerald for primary actions and mint for selections. Pair green online
indicators and gray offline indicators with status labels. Use the theme variables in `addons/control-center/ui/src/theme.css`.

| Variable | Light | Dark |
| --- | --- | --- |
| Page `--bg` | #f7f9fa | #101517 |
| Panel `--surface` | #ffffff | #1a2226 |
| Text `--text` | #142324 | #f1f6f5 |
| Primary action `--primary` | #06795b | #49d7ac |
| Selected text `--accent-text` | #06644e | #73e1bb |
| Border `--border` | #dce5e5 | #303e42 |

## Verification

Build the static UI before compiling the node so the embedded assets match
the current source. The focused Playwright suite runs against a disposable
mock node on loopback port 19088. Set `CRANIBOX_BIN` to test a packaged binary
or `PLAYWRIGHT_CHANNEL=chrome` to use installed Chrome.

```sh
node scripts/build-control-center-ui.cjs
cargo build -p cranibox
npm run test:studio --prefix addons/control-center/ui
```

Check both themes at 375, 768, 861, 1024 and 1440px. Review Chinese and English
labels, keyboard focus, hidden permission prompts, single-device setup and
multi-device navigation. Confirm actual permission persistence separately on
a signed macOS build.
