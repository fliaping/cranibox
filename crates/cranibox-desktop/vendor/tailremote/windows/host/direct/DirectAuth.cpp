#include <winsock2.h>
#include "HostInternal.h"
#include "SettingsStore.h"
#include "PairTray.h"
#include "WinFs.h"
#include <mbedtls/sha256.h>
#include <wtsapi32.h>
#include <algorithm>
#include <cctype>

namespace tv {
bool canPrompt(uint32_t pid) {
    DWORD session = 0;
    if (!ProcessIdToSessionId(pid, &session) || !session || session != WTSGetActiveConsoleSessionId())
        return false;
    WTSINFOEXW* info = nullptr;
    DWORD bytes = 0;
    if (!WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, session, WTSSessionInfoEx,
                                     reinterpret_cast<LPWSTR*>(&info), &bytes)) return false;
    bool ok = bytes >= sizeof(WTSINFOEXW) && info->Level == 1 &&
              info->Data.WTSInfoExLevel1.SessionState == WTSActive &&
              info->Data.WTSInfoExLevel1.SessionFlags == WTS_SESSIONSTATE_UNLOCK;
    WTSFreeMemory(info);
    return ok;
}
}

namespace tv::host_detail {
using Clock = DirectAuth::Clock;
using namespace std::chrono_literals;
namespace {
static std::string toLowerCopy(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}
static bool extractDirectCookie(const Req& req, std::string& out) {
    if (!req.has_header("Cookie")) return false;
    std::string header = req.get_header_value("Cookie");
    size_t pos = 0;
    while (pos <= header.size()) {
        size_t semi = header.find(';', pos);
        std::string part = header.substr(pos, semi == std::string::npos ? std::string::npos : semi - pos);
        part.erase(0, part.find_first_not_of(" \t"));
        auto eq = part.find('=');
        if (eq != std::string::npos && part.substr(0, eq) == "tr_sess") {
            out = part.substr(eq + 1);
            return true;
        }
        if (semi == std::string::npos) break;
        pos = semi + 1;
    }
    return false;
}
void replyAuthError(Res& res, std::string_view msg, int status, int retryAfter = 0) {
    if (retryAfter > 0) res.set_header("Retry-After", std::to_string(retryAfter));
    auto doc = MutJsonDoc::object();
    doc.root().set("error", msg).set("authRequired", true);
    reply(res, doc, status);
}
constexpr size_t kMaxTrackedAuthPeers = 256;

int rateLimitRetryAfterLocked(AuthFailures& authFailures, const std::string& peer, Clock::time_point now) {
    constexpr auto kWindow = std::chrono::seconds(60);
    auto it = authFailures.byPeer.find(peer);
    if (it == authFailures.byPeer.end()) return 0;
    std::erase_if(it->second, [&](const auto& t) { return now - t >= kWindow; });
    if (it->second.empty()) {
        authFailures.byPeer.erase(it);
        return 0;
    }
    if (it->second.size() < 5) return 0;

    const auto oldest = it->second.front();
    auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(now - oldest).count();
    long long remSec = (60000 - elapsedMs + 999) / 1000;
    if (remSec < 1) remSec = 1;
    if (remSec > 60) remSec = 60;
    return static_cast<int>(remSec);
}
void recordAuthFailureLocked(AuthFailures& authFailures, const std::string& peer, Clock::time_point now) {
    constexpr auto kWindow = std::chrono::seconds(60);
    auto it = authFailures.byPeer.find(peer);
    if (it == authFailures.byPeer.end() && authFailures.byPeer.size() >= kMaxTrackedAuthPeers) {
        for (auto cur = authFailures.byPeer.begin(); cur != authFailures.byPeer.end();) {
            std::erase_if(cur->second, [&](const auto& t) { return now - t >= kWindow; });
            if (cur->second.empty()) cur = authFailures.byPeer.erase(cur);
            else ++cur;
        }
        if (authFailures.byPeer.size() >= kMaxTrackedAuthPeers) {
            auto oldestIt = authFailures.byPeer.begin();
            for (auto cur = authFailures.byPeer.begin(); cur != authFailures.byPeer.end(); ++cur) {
                if (cur->second.back() < oldestIt->second.back()) {
                    oldestIt = cur;
                }
            }
            authFailures.byPeer.erase(oldestIt);
        }
    }
    auto& list = authFailures.byPeer[peer];
    std::erase_if(list, [&](const auto& t) { return now - t >= kWindow; });
    list.push_back(now);
}
void clearAuthFailuresLocked(AuthFailures& authFailures, const std::string& peer) {
    authFailures.byPeer.erase(peer);
}
bool originMatches(const std::string& actual, const std::string& expected) {
    return !actual.empty() && toLowerCopy(actual) == toLowerCopy(expected);
}

std::string digest(std::string_view s) {
    unsigned char bytes[32];
    if (mbedtls_sha256((const unsigned char*)s.data(), s.size(), bytes, 0)) return {};
    constexpr char hex[] = "0123456789abcdef";
    std::string out;
    out.reserve(64);
    for (auto b : bytes) {
        out += hex[b >> 4];
        out += hex[b & 15];
    }
    return out;
}

bool available(const HostState& state) {
    const auto& auth = state.auth;
    return auth.trayPid && Clock::now() - auth.traySeen < 4s && (state.test || canPrompt(auth.trayPid));
}

bool blocked(HostState& state, const Req& r, Res& res) {
    const auto peer = directPeerIP(r);
    if (containsValue(state.auth.denied, peer) || !state.directCfg.enabled) {
        replyError(res, "Direct access denied.", 403);
        return true;
    }
    return false;
}

bool limited(AuthFailures& failures, const std::string& peer, Res& res) {
    int retry = rateLimitRetryAfterLocked(failures, peer, Clock::now());
    if (!retry) return false;
    replyAuthError(res, "Too many attempts.", 429, retry);
    return true;
}

bool issue(HostState& state, const Req& r, Res& res, std::string credentialId = {},
           bool once = false, std::string cookie = settings::generateLocalKey()) {
    auto id = digest(cookie);
    if (cookie.empty() || id.empty()) {
        replyError(res, "Session creation failed.", 500);
        return false;
    }
    state.auth.grants[id] = {std::move(credentialId), {}, once, r.isTls};
    res.set_header("Set-Cookie", "tr_sess=" + cookie + "; Path=/; HttpOnly; SameSite=Strict" +
                                  (r.isTls ? "; Secure" : ""));
    return true;
}

bool login(HostState& state, const Req& r, Res& res, JsonVal body, bool link = false) {
    const auto peer = directPeerIP(r);
    if (link && limited(state.authFailures, peer, res)) return false;
    auto method = body.str("method");
    std::string credentialId;
    bool valid = false;
    if (link || (method == "code" && body["code"].isString())) {
        valid = directTokenMatches(link ? r.path.substr(3) : body.str("code"), state.directCfg.token);
    } else if (method == "credential" && body["id"].isString() && body["credential"].isString()) {
        credentialId = body.str("id");
        auto hash = digest(body.str("credential"));
        for (const auto& c : state.auth.trusted) {
            if (c.id == credentialId && constantTimeEqual(c.digest, hash)) {
                valid = true;
                break;
            }
        }
    } else {
        replyAuthError(res, "Invalid authentication request.", 400);
        return false;
    }
    if (!valid) {
        recordAuthFailureLocked(state.authFailures, peer, Clock::now());
        if (!link) replyAuthError(res, "Authentication failed.", 401);
        return false;
    }
    clearAuthFailuresLocked(state.authFailures, peer);
    return issue(state, r, res, credentialId);
}

void requestPair(HostState& state, const Req& r, Res& res, JsonVal body) {
    auto& pair = state.auth.pair;
    const auto peer = directPeerIP(r);
    const auto now = Clock::now();
    if (limited(state.pairRequests, peer, res)) return;
    if (!available(state)) return replyError(res, "Approval unavailable.", 409);
    if (now < pair.expiry) return replyAuthError(res, "Approval in progress.", 429, 1);
    auto name = body.str("name"), platform = body.str("platform");
    if (name.empty() || name.size() > 128 || platform.empty() || platform.size() > 64)
        return replyError(res, "Invalid device information.", 400);
    auto handle = settings::generateLocalKey();
    if (handle.empty()) return replyError(res, "Request creation failed.", 500);
    recordAuthFailureLocked(state.pairRequests, peer, now);
    pair = {handle, peer, name, platform, {}, now + 60s, r.isTls};
    auto doc = MutJsonDoc::object();
    doc.root().set("request", handle).set("expiresIn", 60);
    reply(res, doc, 202);
}

void pairResult(HostState& state, const Req& r, Res& res, JsonVal body) {
    auto& auth = state.auth;
    auto& pair = auth.pair;
    if (Clock::now() >= pair.expiry || pair.peer != directPeerIP(r) || pair.secure != r.isTls ||
        !constantTimeEqual(body.str("request"), pair.request)) {
        return replyError(res, "Request expired.", 410);
    }
    if (pair.decision == "unavailable" || (pair.decision.empty() && !available(state))) {
        pair = {};
        return replyError(res, "Approval unavailable.", 409);
    }
    if (pair.decision.empty()) return replyEmpty(res, 202);
    auto doc = MutJsonDoc::object();
    doc.root().set("ok", true).set("scope", pair.decision);
    if (pair.decision == "persistent") {
        auto id = settings::generateLocalKey(), secret = settings::generateLocalKey();
        auto cookie = settings::generateLocalKey();
        auto hash = digest(secret), cookieHash = digest(cookie);
        if (id.empty() || secret.empty() || cookie.empty() || hash.empty() || cookieHash.empty())
            return replyError(res, "Credential creation failed.", 500);
        auth.trusted.push_back({id, pair.name, pair.platform, hash, r.isTls ? "" : cookieHash});
        if (!auth.save()) {
            auth.trusted.pop_back();
            return replyError(res, "Could not save credential.", 500);
        }
        if (r.isTls) doc.root().set("credentialId", id).set("credential", secret);
        if (!issue(state, r, res, id, false, cookie)) return;
    } else if (!issue(state, r, res, {}, true)) return;
    pair = {};
    reply(res, doc);
}
}

std::string directPeerIP(const Req& req) {
    const auto& ip = req.remote_addr;
    return ip.starts_with("::ffff:") ? ip.substr(7) : ip;
}

bool DirectAuth::load(const std::wstring& dir) {
    credentialsPath = fs::join(dir, L"trusted.json");
    std::string data;
    if (!settings::readPrivateFile(credentialsPath, data)) return false;
    if (data.empty()) return true;
    auto doc = JsonDoc::parse(data);
    if (!doc.isArray()) return false;
    doc.root().forEachArray([&](JsonVal row) {
        auto id = row.str("id"), hash = row.str("digest"), cookie = row.str("cookieDigest");
        if (!settings::isValidLocalKey(id) || !settings::isValidLocalKey(hash) ||
            (!cookie.empty() && !settings::isValidLocalKey(cookie))) return;
        trusted.push_back({id, row.str("name"), row.str("platform"), hash, cookie});
    });
    resetSessions();
    return trusted.size() == doc.root().size();
}

bool DirectAuth::save() const {
    auto doc = MutJsonDoc::array();
    for (const auto& c : trusted) {
        doc.root().pushObj().set("id", c.id).set("name", c.name).set("platform", c.platform)
            .set("digest", c.digest).set("cookieDigest", c.cookieDigest);
    }
    return settings::writePrivateFile(credentialsPath, doc.dump());
}

void DirectAuth::resetSessions() {
    grants.clear();
    for (const auto& c : trusted) {
        if (!c.cookieDigest.empty()) grants[c.cookieDigest].credentialId = c.id;
    }
    pair = {};
}

bool DirectAuth::bind(const std::string& owner, const std::string& sessionId) {
    auto it = grants.find(owner);
    if (it == grants.end()) return false;
    auto& grant = it->second;
    if (!grant.once) return true;
    if (!grant.sessionId.empty()) return false;
    grant.sessionId = sessionId;
    return true;
}

void DirectAuth::end(const std::string& owner, const std::string& sessionId) {
    auto it = grants.find(owner);
    if (it != grants.end() && it->second.once && it->second.sessionId == sessionId) grants.erase(it);
}

bool authorizedLocked(const HostState& state, const Req& req) {
    return state.directCfg.enabled && !containsValue(state.auth.denied, directPeerIP(req)) &&
           state.auth.grants.contains(req.authorizationId);
}

void registerDirectAuth(http::Server& srv, HostState& state) {
    srv.enableDirectTls(state.auth.tls);
    srv.set_pre_routing_handler([&state](Req& r, Res& res) {
        using enum http::Server::HandlerResponse;
        std::lock_guard lock(state.mutex);
        if (blocked(state, r, res)) return Handled;
        auto host = r.get_header_value("Host");
        if (r.has_header("Tailscale-Funnel-Request") || host.empty()) {
            replyError(res, "Direct connection required.", 403);
            return Handled;
        }
        if (r.method == "GET" && (r.path.starts_with("/T/") || r.path.starts_with("/t/")) &&
            r.path.size() > 3 && r.path.find('/', 3) == std::string::npos) {
            if (r.path.substr(3) != "pair") login(state, r, res, {}, true);
            if (res.status != 200) return Handled;
            res.status = 302;
            res.set_header("Location", "/");
            res.set_header("Referrer-Policy", "no-referrer");
            return Handled;
        }
        if (r.path == "/api/direct" || r.path == "/api/settings" || r.path == "/api/peers" ||
            r.path.starts_with("/api/direct/") || r.path == "/api/pair-prompt") {
            replyError(res, "Local access required.", 403);
            return Handled;
        }
        if (r.path == "/api/auth-info" && r.method == "GET") return Unhandled;
        const bool auth = r.method == "POST" && (r.path == "/api/auth" || r.path == "/api/pair-request" ||
                                                  r.path == "/api/pair-result");
        if (!auth) {
            std::string cookie;
            if (extractDirectCookie(r, cookie) && settings::isValidLocalKey(cookie)) {
                auto it = state.auth.grants.find(digest(cookie));
                if (it != state.auth.grants.end() && (!it->second.secure || r.isTls)) {
                    r.authorizationId = it->first;
                    if (r.path == "/api/offer" && it->second.once && !it->second.sessionId.empty()) {
                        replyError(res, "Approval already used.", 403);
                        return Handled;
                    }
                }
            }
            if (!r.path.starts_with("/api/")) return Unhandled;
            if (r.authorizationId.empty()) {
                if (!limited(state.authFailures, directPeerIP(r), res))
                    replyAuthError(res, "Authentication required.", 401);
                return Handled;
            }
        }
        if (r.method != "GET" && r.method != "HEAD") {
            if (!originMatches(r.get_header_value("Origin"), (r.isTls ? "https://" : "http://") + host)) {
                replyError(res, "Open this action from TailRemote.", 403);
                return Handled;
            }
            if (!checkBodyLimit(r, res)) return Handled;
        }
        return Unhandled;
    });
    srv.Get("/api/auth-info", [&state](const Req& r, Res& res) {
        std::lock_guard lock(state.mutex);
        if (blocked(state, r, res)) return;
        auto doc = MutJsonDoc::object();
        doc.root().set("deviceId", state.directCfg.deviceId).set("hostKey", state.directCfg.hostKey);
        auto methods = doc.root().addArr("methods");
        if (available(state)) methods.push("approval");
        methods.push("code").push("credential");
        reply(res, doc);
    });
    auto authenticate = [&state](const Req& r, Res& res) {
        auto body = JsonDoc::parse(r.body);
        std::lock_guard lock(state.mutex);
        if (blocked(state, r, res) || limited(state.authFailures, directPeerIP(r), res)) return;
        if (r.path == "/api/pair-request") return requestPair(state, r, res, body.root());
        if (r.path == "/api/pair-result") return pairResult(state, r, res, body.root());
        if (!login(state, r, res, body.root())) return;
        auto doc = MutJsonDoc::object();
        doc.root().set("ok", true);
        reply(res, doc);
    };
    srv.Post("/api/auth", authenticate);
    srv.Post("/api/pair-request", authenticate);
    srv.Post("/api/pair-result", authenticate);
}

void registerApprovalRoutes(http::Server& server, HostState& state) {
    server.Post("/api/pair-prompt", [&state](const Req& r, Res& res) {
        if (!state.local(r)) return replyError(res, "Local access required.", 403);
        auto doc = JsonDoc::parse(r.body);
        auto pid = DWORD(doc.root().i32("pid"));
        std::vector<std::shared_ptr<Session>> ended;
        std::lock_guard lock(state.mutex);
        auto& auth = state.auth;
        auto& pair = auth.pair;
        if (!pid || (!state.test && !canPrompt(pid))) {
            auth.trayPid = 0;
            if (pair.decision.empty()) pair.decision = "unavailable";
            return replyEmpty(res, 409);
        }
        auth.trayPid = pid;
        auth.traySeen = Clock::now();
        auto decision = doc.root().str("decision");
        if (auth.traySeen >= pair.expiry || !pair.decision.empty()) return replyEmpty(res);
        if (decision.empty()) {
            auto prompt = MutJsonDoc::object();
            prompt.root().set("request", pair.request).set("name", pair.name).set("platform", pair.platform)
                .set("ip", pair.peer);
            return reply(res, prompt);
        }
        if (!constantTimeEqual(pair.request, doc.root().str("request"))) return replyEmpty(res, 410);
        if (decision == "deny") {
            insertUnique(auth.denied, pair.peer);
            for (auto i = state.sessions.begin(); i != state.sessions.end();) {
                if (i->second.direct && i->second.peerIp == pair.peer) {
                    ended.push_back(std::move(i->second.session));
                    i = state.endSession(i);
                } else ++i;
            }
            pair = {};
        } else if (decision == "once" || decision == "persistent" || decision == "unavailable") {
            pair.decision = decision;
        } else return replyEmpty(res, 400);
        replyEmpty(res);
    });
    server.Get("/api/direct/credentials", [&state](const Req& r, Res& res) {
        if (!state.local(r)) return replyError(res, "Local access required.", 403);
        std::lock_guard lock(state.mutex);
        auto doc = MutJsonDoc::array();
        for (const auto& c : state.auth.trusted)
            doc.root().pushObj().set("id", c.id).set("name", c.name).set("platform", c.platform);
        reply(res, doc);
    });
    server.Delete("/api/direct/credentials/{id}", [&state](const Req& r, Res& res) {
        if (!state.local(r)) return replyError(res, "Local access required.", 403);
        std::vector<std::shared_ptr<Session>> ended;
        std::lock_guard lock(state.mutex);
        auto& auth = state.auth;
        auto it = std::find_if(auth.trusted.begin(), auth.trusted.end(), [&](const auto& c) { return c.id == r.segment; });
        if (it == auth.trusted.end()) return replyEmpty(res, 404);
        auto old = std::move(*it);
        auth.trusted.erase(it);
        if (!auth.save()) {
            auth.trusted.push_back(std::move(old));
            return replyError(res, "Could not revoke credential.", 500);
        }
        for (auto i = auth.grants.begin(); i != auth.grants.end();) {
            if (i->second.credentialId == r.segment) i = auth.grants.erase(i);
            else ++i;
        }
        for (auto i = state.sessions.begin(); i != state.sessions.end();) {
            if (i->second.direct && !auth.grants.contains(i->second.owner)) {
                ended.push_back(std::move(i->second.session));
                i = state.endSession(i);
            } else ++i;
        }
        replyEmpty(res);
    });
}
}
