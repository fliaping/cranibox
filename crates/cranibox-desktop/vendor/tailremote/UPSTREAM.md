# TailRemote embedded sources

Upstream [v2.6.0](https://github.com/LewisOrton/tailremote/releases/tag/v2.6.0), commit `802fa091c46cba8fdfdaf42e8d8c26a3a7b77dfe`.

CraniBox builds a subset of the hosts, TailRTC, TailVision and web viewer using 3-way upstream sync (`scripts/sync-tailremote.py`).
Keep CraniBox-specific features in dedicated extension files (`EmbeddedBridge.*`, `PrivacyScreen.*`, `WindowManager.*`, `cranibox-*.js`) with minimal `// [CraniBox]` hooks in upstream files.
Standalone apps, Direct Network pairing UI, and upstream updaters are excluded; CraniBox owns networking, approvals, distribution and updates.
