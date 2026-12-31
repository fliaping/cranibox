#include <winsock2.h>
#include "Host.h"
#include "HostInternal.h"
#include "mdns/DirectMdns.h"
#include "DisplayModes.h"
#include "Firewall.h"
#include "Service.h"
#include "SettingsStore.h"
#include "VirtualDisplay.h"
#include "WinFs.h"
#include <algorithm>
#include <charconv>
#include <cmath>
#include <objbase.h>
#include <roapi.h>
#include <thread>
#include <vector>

namespace tv {
namespace host_detail {
void reply(Res& res, const MutJsonDoc& body, int status) {
    res.status = status;
    res.set_content(body.dump(), "application/json");
}
void replyError(Res& res, std::string_view msg, int status) {
    auto doc = MutJsonDoc::object();
    doc.root().set("error", msg);
    reply(res, doc, status);
}
JsonDoc parseBody(const std::string& text) {
    return JsonDoc::parse(text);
}
void registerPeersRoute(http::Server& server, HostState& state, std::function<void()> onLocalRequest) {
    server.Get("/api/peers", [&state, onLocalRequest = std::move(onLocalRequest)](const Req& r, Res& res) {
        const bool refresh = r.has_param("refresh") && r.get_param_value("refresh") == "1";
        if (refresh && onLocalRequest && state.local && state.local(r)) onLocalRequest();
        std::vector<TailnetPeer> peers;
        bool online = false;
        {
            std::lock_guard lock(state.mutex);
            online = !state.net.authority.empty();
            peers = state.net.peers;
        }
        auto writePeers = [&](const std::vector<TailnetPeer>& list, bool complete) {
            auto outDoc = MutJsonDoc::array();
            for (const auto& p : list) {
                auto row = outDoc.root().pushObj();
                row.set("id", p.id);
                if (!p.deviceId.empty()) row.set("deviceId", p.deviceId);
                row.set("name", p.name)
                   .set("dns", p.dns)
                   .set("os", p.os)
                   .set("url", p.url.empty() ? (p.dns.empty() ? std::string() : ("https://" + p.dns + ":7443")) : p.url)
                   .set("deviceType", p.deviceType.empty() ? "laptop" : p.deviceType)
                   .set("available", p.available)
                   .set("canWake", !p.lan.empty())
                   .set("viewing", p.viewing);
                if (!p.lan.empty()) {
                    row.set("mac", p.lan.front().mac)
                       .set("broadcast", p.lan.front().broadcast)
                       .set("subnet", p.lan.front().subnet);
                }
                if (p.latencyMs) row.set("latencyMs", *p.latencyMs);
                if (!p.networkPath.empty()) row.set("networkPath", p.networkPath);
                if (!p.lastSeen.empty()) row.set("lastSeen", p.lastSeen);
            }
            res.set_header("X-Discovery-Complete", complete ? "1" : "0");
            reply(res, outDoc);
        };
        if (!online) return writePeers({}, true);

        writePeers(state.peerCache.get(peers, refresh), true);
    });
}
} // namespace host_detail
using namespace host_detail;

bool serve(bool test, std::atomic_bool& quitting, void* fixtureWindow, const char* testOutput,
           const HostTestOptions* options, std::string* errOut) {
    if (!test) options = nullptr;
    auto web = options && !options->webDirOverride.empty() ? options->webDirOverride : fs::join(executableDirectory(), L"Web");
    if (!fs::exists(fs::join(web, L"index.html"))) {
        if (errOut) *errOut = "Missing Web assets";
        return false;
    }
    HostState state(options ? options->transferDirectory : std::wstring{});
    state.test = test;
    state.embedded = test && options && options->embedded;
    state.consoleService = state.embedded && options && options->consoleService;
    state.internalKey = state.embedded && options ? options->internalKey : std::string{};
    state.physicalModes = !test || testOutput;
    state.port = options ? options->port : (test ? 17582 : 17581);
    state.localHost = "127.0.0.1:" + std::to_string(state.port);
    state.localKey = settings::generateLocalKey();
    if (state.localKey.empty()) {
        if (errOut) *errOut = "Could not generate local management key";
        return false;
    }
    const std::wstring localKeyOverride = options ? options->localKeyPath : std::wstring{};
    const bool persistLocalKey = !test || !localKeyOverride.empty();
    if (persistLocalKey && !settings::writeLocalKey(state.localKey, localKeyOverride, errOut)) {
        return false;
    }
    struct LocalKeyCleanup {
        bool active = false;
        std::string key;
        std::wstring pathOverride;
        ~LocalKeyCleanup() {
            if (active) settings::removeLocalKey(key, pathOverride);
        }
    } localKeyCleanup{persistLocalKey, state.localKey, localKeyOverride};
    state.web = std::move(web);
    state.directCfg = test ? DirectConfig{} : loadDirectConfig();
    if (!test && state.directCfg.enabled && state.directCfg.token.empty()) {
        state.directCfg.token = generateDirectToken();
        if (!state.directCfg.token.empty()) saveDirectConfig(state.directCfg);
    }
    if (!test || options) {
        auto dir = fs::parentPath(test ? localKeyOverride : settings::defaultLocalKeyPath());
        if (!dir.empty() && state.auth.load(dir)) {
            state.directCfg.hostKey = state.auth.tls.load(fs::join(dir, L"direct.key"));
        }
        state.directCfg.deviceId = settings::loadOrCreateDeviceId(test ? fs::join(dir, L"device.id") : std::wstring{});
    }
    state.restorePending = state.physicalModes;

    http::Server server;
    if (!server.wsaOk()) {
        if (errOut) *errOut = "Winsock initialization failed";
        return false;
    }
    std::mutex directServerMutex;
    uint16_t boundDirectPort = 0;
    std::atomic_bool directBindPending{false};
    std::unique_ptr<http::Server> directServer;
    std::thread directThread;
    DirectMdnsAdvertiser directMdns;

    auto& mutex = state.mutex;
    auto& net = state.net;
    auto& directCfg = state.directCfg;
    auto& directError = state.directError;
    auto& lastSessionError = state.lastSessionError;
    auto& lastSessionErrorAtMs = state.lastSessionErrorAtMs;
    auto& authFailures = state.authFailures;
    auto& rtc = state.rtc;
    auto& transfer = state.transfer;
    auto& sessions = state.sessions;
    auto& restorePending = state.restorePending;
    auto& idleSince = state.idleSince;

    auto syncMdnsLocked = [&] {
        if (test || options || quitting) {
            directMdns.stop();
            return;
        }
        std::string authority;
        bool directOn = false;
        {
            std::lock_guard lock(mutex);
            authority = net.authority;
            directOn = directCfg.enabled;
        }
        const bool hasDirect = directOn && directServer && boundDirectPort > 0;
        std::string hostIP;
        if (hasDirect) {
            auto ifaces = listDirectInterfaces();
            if (!ifaces.empty()) hostIP = ifaces.front().address;
        }
        const auto& devId = directCfg.deviceId;
        if (!authority.empty() && hasDirect && !hostIP.empty()) {
            directMdns.start(deviceName(), hostIP, boundDirectPort, "http", "https://" + authority, devId, directCfg.hostKey);
            return;
        }
        if (!authority.empty()) {
            uint16_t servePort = 7443;
            if (auto colon = authority.rfind(':'); colon != std::string::npos) {
                unsigned long parsed = std::strtoul(authority.c_str() + colon + 1, nullptr, 10);
                if (parsed > 0 && parsed <= 65535) servePort = static_cast<uint16_t>(parsed);
            }
            directMdns.start(deviceName(), {}, servePort, {}, "https://" + authority, devId, directCfg.hostKey);
            return;
        }
        if (hasDirect) {
            directMdns.start(deviceName(), hostIP, boundDirectPort, "http", {}, devId, directCfg.hostKey);
            return;
        }
        directMdns.stop();
    };

    auto syncMdns = [&] {
        std::lock_guard dlock(directServerMutex);
        syncMdnsLocked();
    };

    auto refresh = [&] {
        bool wasConnected = false;
        {
            std::lock_guard lock(mutex);
            wasConnected = !net.authority.empty();
        }
        auto attempt = [&]() -> TailnetResult {
            TailnetResult r;
            if (test) {
                r.net.ip = "127.0.0.1";
                return r;
            }
            r = readTailnet();
            if (!r.ok()) return r;
            if (!configureServe(r.net, r.error, &r.errKind)) {
                if (r.errKind == TailnetErrKind::None) r.errKind = TailnetErrKind::Fatal;
            }
            return r;
        };
        TailnetResult res = attempt();
        if (!res.ok() && res.errKind == TailnetErrKind::Transient && wasConnected) {
            for (int i = 0; i < 10 && !quitting; ++i) Sleep(200);
            if (quitting) return;
            res = attempt();
        }
        Tailnet current = std::move(res.net);
        if (!res.ok()) {
            current.authority.clear();
            current.error = res.error;
        }
        {
            std::lock_guard lock(mutex);
            net = std::move(current);
        }
        syncMdns();
    };
    state.available = [test, fixtureWindow, testOutput, options] {
        if (options && !fixtureWindow && !testOutput) {
            Display d{};
            d.id = "fixture";
            d.bounds = {0, 0, 640, 480};
            return std::vector<Display>{d};
        }
        auto outputs = displays();
        if (test && testOutput)
            std::erase_if(outputs,[&](const auto& d){return d.primary || d.id!=testOutput;});
        if (test && fixtureWindow) {
            auto window = static_cast<HWND>(fixtureWindow);
            auto monitor = MonitorFromWindow(window,MONITOR_DEFAULTTONEAREST);
            std::erase_if(outputs,[&](auto& d) {
                HMONITOR m = d.monitor;
                if (!m && d.output) { DXGI_OUTPUT_DESC info{}; d.output->GetDesc(&info); m = info.Monitor; }
                return m != monitor;
            });
            if (!outputs.empty()) {
                auto& d=outputs.front();
                d.id="fixture"; d.primary=true; d.window=window;
                GetClientRect(window,&d.bounds);
            }
        }
        return outputs;
    };
    auto restoreModes = [&] {
        bool complete=true;
        for (auto& d : state.available()) if (!modes::restore(d)) complete=false;
        return complete;
    };
    using Clock = std::chrono::steady_clock;
    state.local = [&state](const Req& r){
        if (r.has_header("X-Forwarded-For")) return false;
        const auto host = r.get_header_value("Host");
        if (state.test) {
            return host == state.localHost ||
                   host == "localhost" ||
                   host.starts_with("localhost:") ||
                   host.starts_with("127.0.0.1:");
        }
        return host == state.localHost &&
               !state.localKey.empty() &&
               constantTimeEqual(r.get_header_value(settings::kLocalKeyHeader), state.localKey);
    };
    registerTailnetAuth(server, state);
    // [CraniBox] Standalone TailRemote approval routes and updater notifications are disabled in embedded mode.
    auto stopDirectServer = [&] {
        std::lock_guard dlock(directServerMutex);
        directMdns.stop();
        if (directServer) {
            directServer->stop();
        }
        if (directThread.joinable()) directThread.join();
        directServer.reset();
        boundDirectPort = 0;
    };

    bool directFirewallSynced = true;
    auto applyDirectConfigLocked = [&](const DirectConfig& next, bool persist, std::string* applyErr = nullptr,
                                       std::vector<std::shared_ptr<Session>>* revoked = nullptr) -> bool {
        auto publishLocked = [&] {
            if (revoked && ((!next.enabled && directCfg.enabled) || next.token != directCfg.token)) {
                state.auth.resetSessions();
                for (auto it = sessions.begin(); it != sessions.end();) {
                    if (it->second.direct) {
                        revoked->push_back(std::move(it->second.session));
                        it = state.endSession(it);
                    } else ++it;
                }
            }
            directCfg = next;
            authFailures.clear();
        };
        auto syncDirectFirewall = [&](uint16_t port) -> bool {
            if (test || options) return true;
            if (ensureFirewallRules({}, port)) return true;
            if (!persist) return false;
            return requestElevatedFirewallSync();
        };
        if (!next.enabled) {
            if (persist && !saveDirectConfig(next, applyErr)) return false;
            if (directServer) directServer->stop();
            if (directThread.joinable()) directThread.join();
            directServer.reset();
            boundDirectPort = 0;
            directBindPending.store(false, std::memory_order_release);
            directFirewallSynced = syncDirectFirewall(0);
            {
                std::lock_guard lock(mutex);
                publishLocked();
                if (!directFirewallSynced && persist) {
                    directError = "Could not update Windows Firewall rule";
                    if (applyErr) *applyErr = directError;
                } else {
                    directError.clear();
                }
            }
            syncMdnsLocked();
            return directFirewallSynced || !persist;
        }
        if (next.hostKey.empty() || next.deviceId.empty()) {
            std::lock_guard lock(mutex);
            directError = "Could not load Direct identity";
            if (applyErr) *applyErr = directError;
            return false;
        }
        if (directServer && boundDirectPort == next.port) {
            if (persist && !saveDirectConfig(next, applyErr)) return false;
            directBindPending.store(false, std::memory_order_release);
            if (persist && !directFirewallSynced) {
                directFirewallSynced = syncDirectFirewall(next.port);
            }
            {
                std::lock_guard lock(mutex);
                publishLocked();
                if (!directFirewallSynced && persist) {
                    directError = "Could not update Windows Firewall rule for port " + std::to_string(next.port);
                    if (applyErr) *applyErr = directError;
                } else {
                    directError.clear();
                }
            }
            syncMdnsLocked();
            return directFirewallSynced || !persist;
        }

        auto srv = std::make_unique<http::Server>();
        if (!srv->wsaOk()) {
            std::string err = "Winsock initialization failed";
            if (applyErr) *applyErr = err;
            std::lock_guard lock(mutex);
            directError = err;
            return false;
        }
        registerDirectAuth(*srv, state);
        registerCommonRoutes(*srv, true, state);

        if (!srv->bind_to_port(options ? "127.0.0.1" : "0.0.0.0", next.port)) {
            std::string err = "Could not bind Direct Network port " + std::to_string(next.port);
            if (applyErr) *applyErr = err;
            std::lock_guard lock(mutex);
            directError = err;
            return false;
        }
        // Persist configuration before stopping the previous listener.
        if (persist && !saveDirectConfig(next, applyErr)) {
            srv->stop();
            return false;
        }
        if (directServer) directServer->stop();
        if (directThread.joinable()) directThread.join();
        directServer.reset();
        boundDirectPort = 0;
        http::Server* raw = srv.get();
        std::thread nextThread([raw] { raw->listen_after_bind(); });
        {
            std::lock_guard lock(mutex);
            publishLocked();
            directError.clear();
        }
        directServer = std::move(srv);
        boundDirectPort = next.port;
        directBindPending.store(false, std::memory_order_release);
        directThread = std::move(nextThread);
        syncMdnsLocked();
        directFirewallSynced = syncDirectFirewall(next.port);
        if (!directFirewallSynced && persist) {
            std::string err = "Could not update Windows Firewall rule for port " + std::to_string(next.port);
            if (applyErr) *applyErr = err;
            std::lock_guard lock(mutex);
            directError = err;
            return false;
        }
        return true;
    };

    registerCommonRoutes(server, false, state);
    registerPeersRoute(server, state, [&] {
    });
    server.Post("/api/settings", [&](const Req& r,Res& res){
        if (!state.local(r) || test) return replyError(res, "Local settings required", 403);
        auto bodyDoc = parseBody(r.body);
        if (!bodyDoc) return replyError(res, "Invalid JSON body", 400);
        auto body = bodyDoc.root();
        std::string saveErr;
        if (!saveSettings(body, &saveErr)) {
            return replyError(res, saveErr.empty() ? "Could not save settings" : saveErr, 400);
        }
        auto outDoc = MutJsonDoc::object();
        outDoc.root().set("ok", true);
        reply(res, outDoc);
    });
    server.Post("/api/direct", [&](const Req& r, Res& res){
        if (!state.local(r) || (test && !options)) return replyError(res, "Local access required.", 403);
        auto bodyDoc = parseBody(r.body);
        if (!bodyDoc) return replyError(res, "Invalid JSON body", 400);
        auto body = bodyDoc.root();
        if (!body.isObject()) return replyError(res, "Expected a JSON object", 400);
        std::vector<std::shared_ptr<Session>> revoked;
        {
            std::lock_guard dlock(directServerMutex);
            DirectConfig next;
            {
                std::lock_guard lock(mutex);
                next = directCfg;
            }
            if (body["enabled"].isBool())
                next.enabled = body.boolean("enabled");
            if (auto pv = body["port"]; !pv.isNull()) {
                if (!pv.isInt())
                    return replyError(res, "Direct port must be between 1024 and 65535 (excluding 7443 and 17581).", 400);
                int p = pv.i32();
                if (!isValidDirectPort(p))
                    return replyError(res, "Direct port must be between 1024 and 65535 (excluding 7443 and 17581).", 400);
                next.port = static_cast<uint16_t>(p);
            }
            if (body.boolean("rotateToken", false) || (next.enabled && next.token.empty())) {
                std::string tokErr;
                next.token = generateDirectToken(&tokErr);
                if (next.token.empty()) return replyError(res, tokErr.empty() ? "Failed to generate random token" : tokErr, 500);
            }
            std::string applyErr;
            if (!applyDirectConfigLocked(next, !test, &applyErr, &revoked)) {
                return replyError(res, applyErr.empty() ? "Could not apply Direct Network settings" : applyErr, 500);
            }
            std::lock_guard lock(mutex);
            reply(res, directStatusDoc(directCfg, directError, true));
        }
        // Release revoked Direct sessions after both locks.
    });
    if (state.port == 0) state.port = server.bind_to_any_port("127.0.0.1");
    else if (!server.bind_to_port("127.0.0.1", state.port)) state.port = -1;
    if (state.port <= 0) {
        if (errOut) *errOut = "TailRemote port is already in use";
        return false;
    }
    state.localHost = "127.0.0.1:" + std::to_string(state.port);
    if (!test && directCfg.enabled) {
        std::lock_guard dlock(directServerMutex);
        if (!applyDirectConfigLocked(directCfg, false)) {
            directBindPending.store(true, std::memory_order_release);
        }
    }
    rtc.startHevcProbe();
    if (test) refresh();
    std::jthread maintenance([&](std::stop_token stop){
        if (!test && !stop.stop_requested() && !quitting) refresh();
        unsigned ticks = 0;
        bool powerActive = false;
        while (!stop.stop_requested() && !quitting) {
            Sleep(200);
            bool hasSessions = false;
            if (++ticks % 5 == 0) {
                std::vector<std::shared_ptr<Session>> expired;
                bool shouldRestore = false;
                {
                    std::lock_guard lock(mutex);
                    for (const auto& [k, active] : sessions) {
                        recordSessionDiagLocked(state, active.session->diagnostics());
                    }
                    for (auto it = sessions.begin(); it != sessions.end(); ) {
                        if (it->second.session->expired()) {
                            expired.push_back(std::move(it->second.session));
                            it = state.endSession(it);
                        } else {
                            ++it;
                        }
                    }
                    hasSessions = !sessions.empty();
                    if (restorePending && sessions.empty()) {
                        auto now=Clock::now();
                        if (!idleSince) idleSince=now;
                        if (now-*idleSince >= std::chrono::seconds(3)) {
                            shouldRestore = true;
                        }
                    }
                }
                if (hasSessions) {
                    std::lock_guard lock(mutex);
                    state.privacyHadActiveSession = true;
                    state.privacyDisconnectSince.reset();
                } else {
                    bool shouldRunDisconnectCleanup = false;
                    bool shouldLock = false;
                    {
                        std::lock_guard lock(mutex);
                        if (sessions.empty() && state.privacyHadActiveSession) {
                            auto now = Clock::now();
                            if (!state.privacyDisconnectSince) {
                                state.privacyDisconnectSince = now;
                            } else if (now - *state.privacyDisconnectSince >= std::chrono::seconds(3)) {
                                shouldRunDisconnectCleanup = true;
                                shouldLock = !test && state.privacyLockOnDisconnect && state.privacyReason != "local_exit" && !state.privacyExtendSession;
                                state.privacyHadActiveSession = false;
                                state.privacyUserDisabledInSession = false;
                                state.privacyExtendSession = false;
                                state.privacyDisconnectSince.reset();
                                state.privacyReason = "session_end";
                            }
                        }
                    }
                    if (shouldRunDisconnectCleanup) {
                        if (shouldLock) {
                            state.privacyScreen.lockAndDisableOnDisconnect();
                        } else if (state.privacyScreen.isEnabled()) {
                            state.privacyScreen.setEnabled(false);
                        }
                    }
                }
                if (shouldRestore) {
                    std::lock_guard modeLock(state.displayModeMutex);
                    std::lock_guard lock(mutex);
                    if (restorePending && sessions.empty() &&
                        idleSince && (Clock::now() - *idleSince >= std::chrono::seconds(3))) {
                        restorePending = !restoreModes();
                        idleSince = Clock::now();
                    }
                }
                // Release expired sessions outside `mutex`.
            } else {
                std::lock_guard lock(mutex);
                hasSessions = !sessions.empty();
            }
            if (hasSessions != powerActive) {
                powerActive = hasSessions;
                if (powerActive) {
                    transfer.syncSequence();
                }
                SetThreadExecutionState(powerActive
                    ? (ES_CONTINUOUS | ES_DISPLAY_REQUIRED | ES_SYSTEM_REQUIRED)
                    : ES_CONTINUOUS);
            }
            if (!test && directBindPending.load(std::memory_order_acquire) && ticks % 10 == 0) {
                std::lock_guard dlock(directServerMutex);
                DirectConfig retryCfg;
                {
                    std::lock_guard lock(mutex);
                    retryCfg = directCfg;
                }
                if (!retryCfg.enabled) {
                    directBindPending.store(false, std::memory_order_release);
                } else if (!directServer || boundDirectPort != retryCfg.port) {
                    applyDirectConfigLocked(retryCfg, false);
                } else {
                    directBindPending.store(false, std::memory_order_release);
                }
            }
            if (!test && ticks % 25 == 0) {
                settings::refreshLocalKeyAcl({}, true);
            }
            if (!test && ticks == 75 && !rtc.hevcSupported()) {
                HRESULT hrCom = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
                rtc.ensureHevcSupported();
                if (SUCCEEDED(hrCom)) CoUninitialize();
            }
            if (hasSessions && ticks % 2 == 0) {
                auto event = transfer.pollClipboard();
                std::vector<std::shared_ptr<Session>> targets;
                {
                    std::lock_guard lock(mutex);
                    targets.reserve(sessions.size());
                    for (const auto& [k, active] : sessions) targets.push_back(active.session);
                }
                for (const auto& s : targets) {
                    if (event) s->sendClipboard(*event);
                    else s->flushPendingClipboard();
                }
            }
            if (ticks % 100 == 0) expireAuthFailures(state);
            bool online = false;
            {
                std::lock_guard lock(mutex);
                online = !net.authority.empty();
            }
            if ((online && ticks % 100 == 0) || (!online && ticks % 40 == 0)) refresh();
        }
        if (powerActive) SetThreadExecutionState(ES_CONTINUOUS);
        server.stop();
    });
    if (options && options->listening) options->listening(state.port);
    server.listen_after_bind();
    stopDirectServer();
    maintenance.request_stop();
    maintenance.join();
    directMdns.stop();
    sessions.clear();
    state.privacyScreen.shutdown();
    if (state.physicalModes) restoreModes();
    return true;
}
}
