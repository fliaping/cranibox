#include <winsock2.h>
#include "Host.h"
#include "HostInternal.h"
#include "DisplayModes.h"
#include "Firewall.h"
#include "Service.h"
#include "VirtualDisplay.h"
#include "WinFs.h"
#include <algorithm>
#include <charconv>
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
} // namespace host_detail
using namespace host_detail;

bool serve(bool test, std::atomic_bool& quitting, void* fixtureWindow, const char* testOutput,
           const HostTestOptions* options, std::string* errOut) {
    if (!test) options = nullptr;
    const bool physicalModes = !test || testOutput;
    int port = options ? options->port : (test ? 17582 : 17581);
    std::string localHost = "127.0.0.1:" + std::to_string(port);
    auto web = options && !options->webDirOverride.empty() ? options->webDirOverride : fs::join(executableDirectory(), L"Web");
    if (!fs::exists(fs::join(web, L"index.html"))) {
        if (errOut) *errOut = "Missing Web assets";
        return false;
    }
    http::Server server;
    if (!server.wsaOk()) {
        if (errOut) *errOut = "Winsock initialization failed";
        return false;
    }
    std::mutex mutex;
    std::mutex directServerMutex;
    Tailnet net;
    DirectConfig directCfg = test ? DirectConfig{} : loadDirectConfig();
    if (!test && directCfg.enabled && directCfg.token.empty()) {
        directCfg.token = generateDirectToken();
        if (!directCfg.token.empty()) saveDirectConfig(directCfg);
    }
    std::string directError;
    std::string lastSessionError;
    uint64_t lastSessionErrorAtMs = 0;
    uint16_t boundDirectPort = 0;
    std::atomic_bool directBindPending{false};
    std::unique_ptr<http::Server> directServer;
    std::thread directThread;
    AuthFailures authFailures;
    Rtc rtc;
    Transfer transfer(options ? options->transferDirectory : std::wstring{});
    SessionMap sessions;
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
        std::lock_guard lock(mutex);
        net = std::move(current);
    };
    const std::function<std::vector<Display>()> available = [&] {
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
        for (auto& d : available()) if (!modes::restore(d)) complete=false;
        return complete;
    };
    using Clock = std::chrono::steady_clock;
    std::optional<Clock::time_point> idleSince;
    bool restorePending=physicalModes;
    const std::function<bool(const Req&)> local = [&](const Req& r){ return r.get_header_value("Host") == localHost && !r.has_header("X-Forwarded-For"); };
    registerTailnetAuth(server, test, port, local, mutex, net);
    updater::RemoteManager updaterMgr;
    updaterMgr.setOnStateChanged([&](const updater::RemoteSnapshot& snap) {
        if (quitting) return;
        auto msgDoc = MutJsonDoc::object();
        msgDoc.root().set("type", "host-update-state");
        host_detail::writeUpdateStatus(msgDoc.root().addObj("update"), snap);
        const std::string msg = msgDoc.dump();
        std::vector<std::shared_ptr<Session>> targets;
        {
            std::lock_guard lock(mutex);
            targets.reserve(sessions.size());
            for (const auto& [k, active] : sessions) targets.push_back(active.session);
        }
        for (const auto& s : targets) s->sendMessage(msg);
    });
    auto registerCommonRoutes = [&](http::Server& srv, bool isDirect) {
        host_detail::registerCommonRoutes(srv, isDirect, test, physicalModes, web, local, available,
                                          mutex, net, rtc, transfer, updaterMgr, sessions, directCfg,
                                          directError, lastSessionError, lastSessionErrorAtMs,
                                          restorePending, idleSince);
    };

    auto stopDirectServer = [&] {
        std::lock_guard dlock(directServerMutex);
        if (directServer) {
            directServer->stop();
        }
        if (directThread.joinable()) directThread.join();
        directServer.reset();
        boundDirectPort = 0;
    };

    auto applyDirectConfigLocked = [&](const DirectConfig& next, bool persist, std::string* applyErr = nullptr) -> bool {
        if (!next.enabled) {
            if (persist && !saveDirectConfig(next, applyErr)) return false;
            if (directServer) directServer->stop();
            if (directThread.joinable()) directThread.join();
            directServer.reset();
            boundDirectPort = 0;
            directBindPending.store(false, std::memory_order_release);
            std::lock_guard lock(mutex);
            directCfg = next;
            directError.clear();
            return true;
        }
        if (directServer && boundDirectPort == next.port) {
            if (persist && !saveDirectConfig(next, applyErr)) return false;
            directBindPending.store(false, std::memory_order_release);
            std::lock_guard lock(mutex);
            directCfg = next;
            directError.clear();
            return true;
        }

        auto srv = std::make_unique<http::Server>();
        if (!srv->wsaOk()) {
            std::string err = "Winsock initialization failed";
            if (applyErr) *applyErr = err;
            std::lock_guard lock(mutex);
            directError = err;
            return false;
        }
        registerDirectAuth(*srv, mutex, directCfg, authFailures);
        registerCommonRoutes(*srv, true);

        if (!test && !options) ensureFirewallRules();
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
            directCfg = next;
            directError.clear();
        }
        directServer = std::move(srv);
        boundDirectPort = next.port;
        directBindPending.store(false, std::memory_order_release);
        directThread = std::move(nextThread);
        return true;
    };

    struct ProgressiveDiscovery {
        std::mutex mu;
        std::condition_variable cv;
        bool running = false;
        bool finished = false;
        std::vector<TailnetPeer> partial;
        std::thread worker;
    } progDisc;
    auto joinProgDisc = [&] {
        std::thread toJoin;
        {
            std::lock_guard lock(progDisc.mu);
            progDisc.cv.notify_all();
            if (progDisc.worker.joinable()) toJoin = std::move(progDisc.worker);
        }
        if (toJoin.joinable()) toJoin.join();
    };

    registerCommonRoutes(server, false);
    server.Get("/api/peers", [&](const Req& r, Res& res){
        if (!local(r)) return replyError(res, "Local settings required", 403);
        if (!test) updaterMgr.checkIfStale(resolvedLanguage(), skippedUpdateVersion());
        std::vector<TailnetPeer> peers;
        bool online = false;
        {std::lock_guard lock(mutex); online = !net.authority.empty(); peers = net.peers;}
        auto writePeers = [&](const std::vector<TailnetPeer>& list, bool complete) {
            auto outDoc = MutJsonDoc::array();
            for (const auto& p : list) {
                auto row = outDoc.root().pushObj();
                row.set("id", p.id)
                   .set("name", p.name)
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

        const bool progressive = r.has_param("progressive") && r.get_param_value("progressive") == "1";
        if (!progressive) {
            auto found = availableDesktops(peers);
            return writePeers(found, true);
        }

        size_t seen = 0;
        if (r.has_param("seen")) {
            auto val = r.get_param_value("seen");
            uint64_t parsed = 0;
            auto [end, ec] = std::from_chars(val.data(), val.data() + val.size(), parsed);
            if (ec == std::errc{} && end == val.data() + val.size()) seen = static_cast<size_t>(parsed);
        }
        std::thread prevWorker;
        std::vector<TailnetPeer> snapshot;
        bool complete = true;
        {
            std::unique_lock lock(progDisc.mu);
            if (!progDisc.running && (!progDisc.finished || seen == 0)) {
                if (progDisc.worker.joinable()) prevWorker = std::move(progDisc.worker);
                progDisc.running = true;
                progDisc.finished = false;
                progDisc.partial.clear();
                progDisc.worker = std::thread([&progDisc, peers = std::move(peers)]() {
                    auto finalList = availableDesktops(peers, [&](const std::vector<TailnetPeer>& partial) {
                        std::lock_guard lk(progDisc.mu);
                        progDisc.partial = partial;
                        progDisc.cv.notify_all();
                    });
                    std::lock_guard lk(progDisc.mu);
                    progDisc.partial = std::move(finalList);
                    progDisc.running = false;
                    progDisc.finished = true;
                    progDisc.cv.notify_all();
                });
            }
            if (prevWorker.joinable()) {
                lock.unlock();
                prevWorker.join();
                lock.lock();
            }
            progDisc.cv.wait_for(lock, std::chrono::seconds(15), [&] {
                return quitting.load() || !progDisc.running || progDisc.partial.size() > seen;
            });
            snapshot = progDisc.partial;
            complete = !progDisc.running || quitting.load();
        }
        writePeers(snapshot, complete);
    });
    server.Post("/api/settings", [&](const Req& r,Res& res){
        if (!local(r) || test) return replyError(res, "Local settings required", 403);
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
        if (!local(r) || (test && !options)) return replyError(res, "Local access required.", 403);
        auto bodyDoc = parseBody(r.body);
        if (!bodyDoc) return replyError(res, "Invalid JSON body", 400);
        auto body = bodyDoc.root();
        if (!body.isObject()) return replyError(res, "Expected a JSON object", 400);
        std::vector<std::shared_ptr<Session>> revoked;
        {
            std::lock_guard dlock(directServerMutex);
            DirectConfig prev;
            {
                std::lock_guard lock(mutex);
                prev = directCfg;
            }
            DirectConfig next = prev;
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
            const bool revokeDirect = (!next.enabled && prev.enabled) || (next.token != prev.token);
            std::string applyErr;
            if (!applyDirectConfigLocked(next, !test, &applyErr)) {
                return replyError(res, applyErr.empty() ? "Could not apply Direct Network settings" : applyErr, 500);
            }
            if (revokeDirect) {
                std::lock_guard lock(mutex);
                for (auto it = sessions.begin(); it != sessions.end(); ) {
                    if (it->second.direct) {
                        revoked.push_back(std::move(it->second.session));
                        it = sessions.erase(it);
                    } else {
                        ++it;
                    }
                }
            }
            std::lock_guard lock(mutex);
            reply(res, directStatusDoc(directCfg, directError, true));
        }
        // Release revoked Direct sessions after both locks.
    });
    if (port == 0) port = server.bind_to_any_port("127.0.0.1");
    else if (!server.bind_to_port("127.0.0.1", port)) port = -1;
    if (port <= 0) {
        if (errOut) *errOut = "TailRemote port is already in use";
        return false;
    }
    localHost = "127.0.0.1:" + std::to_string(port);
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
                {
                    std::lock_guard lock(mutex);
                    for (const auto& [k, active] : sessions) {
                        auto d = active.session->diagnostics();
                        if (!d.error.empty()) {
                            lastSessionError = d.error;
                            lastSessionErrorAtMs = GetTickCount64();
                        } else if (d.connectedAtMs > lastSessionErrorAtMs) {
                            lastSessionError.clear();
                        }
                    }
                    for (auto it = sessions.begin(); it != sessions.end(); ) {
                        if (it->second.session->expired()) {
                            expired.push_back(std::move(it->second.session));
                            it = sessions.erase(it);
                        } else {
                            ++it;
                        }
                    }
                    hasSessions = !sessions.empty();
                    if (restorePending && sessions.empty()) {
                        auto now=Clock::now();
                        if (!idleSince) idleSince=now;
                        if (now-*idleSince >= std::chrono::seconds(3)) {
                            restorePending=!restoreModes();
                            idleSince=now;
                        }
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
                    if (!test) updaterMgr.checkIfStale(resolvedLanguage(), skippedUpdateVersion());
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
            if (!test && ticks == 75 && !rtc.hevcSupported()) {
                HRESULT hrCom = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
                rtc.ensureHevcSupported();
                if (SUCCEEDED(hrCom)) CoUninitialize();
            }
            if (!test && (ticks == 50 || ticks % 108000 == 0)) {
                updaterMgr.checkAsync(resolvedLanguage(), skippedUpdateVersion());
            }
            if (hasSessions && ticks % 2 == 0) {
                if (auto event = transfer.pollClipboard()) {
                    std::vector<std::shared_ptr<Session>> targets;
                    {
                        std::lock_guard lock(mutex);
                        targets.reserve(sessions.size());
                        for (const auto& [k, active] : sessions) targets.push_back(active.session);
                    }
                    for (const auto& s : targets) s->sendMessage(*event);
                }
            }
            if (ticks % 100 == 0) expireAuthFailures(mutex, authFailures);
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
    if (options && options->listening) options->listening(port);
    server.listen_after_bind();
    stopDirectServer();
    maintenance.request_stop();
    maintenance.join();
    joinProgDisc();
    sessions.clear();
    if (physicalModes) restoreModes();
    return true;
}
}
