#include <winsock2.h>
#include "HostInternal.h"
#include "WinFs.h"
#include <iphlpapi.h>
#include <tlhelp32.h>
#include <winsvc.h>
#include <algorithm>
#include <cctype>
#include <vector>

namespace tv::host_detail {
using Clock = std::chrono::steady_clock;

static std::string trim(std::string s) {
    auto start = s.find_first_not_of(" \t\r\n");
    if (start == std::string::npos) return {};
    return s.substr(start, s.find_last_not_of(" \t\r\n") - start + 1);
}
static std::string toLowerCopy(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}
std::string peerIP(const Req& req) {
    auto chain = req.get_header_value("X-Forwarded-For");
    auto pos = chain.find_last_of(',');
    if (pos != std::string::npos) chain.erase(0, pos + 1);
    return trim(chain);
}
std::string directPeerIP(const Req& req) {
    return req.remote_addr.empty() ? "unknown" : req.remote_addr;
}
bool isDirectCookieValid(const Req& req, const std::string& token) {
    if (token.empty() || !req.has_header("Cookie")) return false;
    std::string header = req.get_header_value("Cookie");
    size_t pos = 0;
    while (pos <= header.size()) {
        size_t semi = header.find(';', pos);
        std::string part = trim(header.substr(pos, semi == std::string::npos ? std::string::npos : semi - pos));
        auto eq = part.find('=');
        if (eq != std::string::npos && part.substr(0, eq) == "tr_direct") {
            return constantTimeEqual(part.substr(eq + 1), token);
        }
        if (semi == std::string::npos) break;
        pos = semi + 1;
    }
    return false;
}

namespace {
void replyAuthError(Res& res, std::string_view msg, int status) {
    auto doc = MutJsonDoc::object();
    doc.root().set("error", msg).set("authRequired", true);
    reply(res, doc, status);
}
bool originMatches(const std::string& actual, const std::string& expected) {
    return !actual.empty() && toLowerCopy(actual) == toLowerCopy(expected);
}
std::string makeDirectCookie(const std::string& token, bool secure) {
    std::string c = "tr_direct=" + token + "; HttpOnly; SameSite=Lax; Path=/";
    if (secure) c += "; Secure";
    return c;
}
bool isLoopbackPeerSystemTailscaled(int clientPort, int serverPort) {
    if (clientPort <= 0 || clientPort > 65535 || serverPort <= 0 || serverPort > 65535) return false;
    ULONG size = 0;
    if (GetExtendedTcpTable(nullptr, &size, FALSE, AF_INET, TCP_TABLE_OWNER_PID_CONNECTIONS, 0) !=
            ERROR_INSUFFICIENT_BUFFER ||
        size == 0) {
        return false;
    }
    std::vector<BYTE> buf(size);
    if (GetExtendedTcpTable(buf.data(), &size, FALSE, AF_INET, TCP_TABLE_OWNER_PID_CONNECTIONS, 0) != NO_ERROR) {
        return false;
    }
    const auto* table = reinterpret_cast<const MIB_TCPTABLE_OWNER_PID*>(buf.data());
    const DWORD loopbackNet = htonl(INADDR_LOOPBACK);
    const u_short clientPortNet = htons(static_cast<u_short>(clientPort));
    const u_short serverPortNet = htons(static_cast<u_short>(serverPort));
    DWORD peerPid = 0;
    for (DWORD i = 0; i < table->dwNumEntries; ++i) {
        const auto& row = table->table[i];
        if (row.dwLocalAddr == loopbackNet && row.dwRemoteAddr == loopbackNet &&
            static_cast<u_short>(row.dwLocalPort) == clientPortNet &&
            static_cast<u_short>(row.dwRemotePort) == serverPortNet) {
            peerPid = row.dwOwningPid;
            break;
        }
    }
    if (peerPid == 0) return false;

    // Query SCM for the running Tailscale service PID first.
    DWORD servicePid = 0;
    if (SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT)) {
        if (SC_HANDLE svc = OpenServiceW(scm, L"Tailscale", SERVICE_QUERY_STATUS)) {
            SERVICE_STATUS_PROCESS ssp{};
            DWORD needed = 0;
            if (QueryServiceStatusEx(svc, SC_STATUS_PROCESS_INFO, reinterpret_cast<LPBYTE>(&ssp),
                                     sizeof(ssp), &needed) &&
                ssp.dwCurrentState == SERVICE_RUNNING && ssp.dwProcessId != 0) {
                servicePid = ssp.dwProcessId;
            }
            CloseServiceHandle(svc);
        }
        CloseServiceHandle(scm);
    }
    if (servicePid != 0 && servicePid == peerPid) return true;

    HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, peerPid);
    if (!proc) {
        // Match LocalSystem tailscaled.exe child workers of the SCM service PID.
        if (GetLastError() != ERROR_ACCESS_DENIED || servicePid == 0) return false;
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (snap == INVALID_HANDLE_VALUE) return false;
        PROCESSENTRY32W pe{};
        pe.dwSize = sizeof(pe);
        bool matchedSubproc = false;
        if (Process32FirstW(snap, &pe)) {
            do {
                if (pe.th32ProcessID == peerPid) {
                    matchedSubproc = (pe.th32ParentProcessID == servicePid &&
                                      _wcsicmp(pe.szExeFile, L"tailscaled.exe") == 0);
                    break;
                }
            } while (Process32NextW(snap, &pe));
        }
        CloseHandle(snap);
        return matchedSubproc;
    }
    wchar_t imgBuf[MAX_PATH]{};
    DWORD imgLen = ARRAYSIZE(imgBuf);
    bool imageOk = false;
    if (QueryFullProcessImageNameW(proc, 0, imgBuf, &imgLen)) {
        auto imgName = fs::filename(std::wstring_view(imgBuf, imgLen));
        imageOk = (_wcsicmp(imgName.c_str(), L"tailscaled.exe") == 0);
    }
    bool isSystem = false;
    if (imageOk) {
        HANDLE tok = nullptr;
        if (OpenProcessToken(proc, TOKEN_QUERY, &tok)) {
            DWORD tokSize = 0;
            GetTokenInformation(tok, TokenUser, nullptr, 0, &tokSize);
            if (tokSize > 0) {
                std::vector<BYTE> tokBuf(tokSize);
                if (GetTokenInformation(tok, TokenUser, tokBuf.data(), tokSize, &tokSize)) {
                    const auto* user = reinterpret_cast<const TOKEN_USER*>(tokBuf.data());
                    isSystem = user->User.Sid && IsWellKnownSid(user->User.Sid, WinLocalSystemSid);
                }
            }
            CloseHandle(tok);
        }
    }
    CloseHandle(proc);
    return imageOk && isSystem;
}

bool checkBodyLimit(const Req& r, Res& res) {
    if (r.method == "GET" || r.method == "HEAD" || r.path == "/api/files/upload") return true;
    if (r.has_header("Transfer-Encoding") && !trim(r.get_header_value("Transfer-Encoding")).empty()) {
        replyError(res, "Chunked transfer encoding is not supported on this endpoint", 411);
        return false;
    }
    const size_t limit = r.path == "/api/clipboard" ? (4 * 1024 * 1024) : (512 * 1024);
    if (r.contentLength > limit) {
        replyError(res, "Request body too large", 413);
        return false;
    }
    return true;
}
} // namespace

void registerTailnetAuth(http::Server& server, const bool& test, const int& port,
                         const std::function<bool(const Req&)>& local, std::mutex& mutex, const Tailnet& net) {
    server.set_pre_routing_handler([&](const Req& r, Res& res) {
        bool hostLocal = local(r);
        auto host = r.get_header_value("Host");
        bool allowed = hostLocal;
        if (!allowed && !test && !r.has_header("Tailscale-Funnel-Request")) {
            if (isLoopbackPeerSystemTailscaled(r.remote_port, port)) {
                std::lock_guard lock(mutex);
                if (host == net.authority && !host.empty()) {
                    auto ip = peerIP(r);
                    if (!ip.empty()) {
                        if (std::find(net.selfIps.begin(), net.selfIps.end(), ip) != net.selfIps.end()) {
                            allowed = true;
                        } else {
                            for (const auto& p : net.peers)
                                if (std::find(p.ips.begin(), p.ips.end(), ip) != p.ips.end()) {allowed = true; break;}
                        }
                    }
                }
            }
        }
        if (!allowed || r.has_header("Tailscale-Funnel-Request") ||
            (r.method != "GET" && r.method != "HEAD" && r.get_header_value("Origin") != (hostLocal ? "http://" : "https://") + host)) {
            replyError(res, "Private same-origin connection required", 403);
            return http::Server::HandlerResponse::Handled;
        }
        if (!checkBodyLimit(r, res)) {
            return http::Server::HandlerResponse::Handled;
        }
        return http::Server::HandlerResponse::Unhandled;
    });
}

void registerDirectAuth(http::Server& srv, std::mutex& mutex, const DirectConfig& directCfg,
                        AuthFailures& authFailures) {
    srv.set_pre_routing_handler([&](const Req& r, Res& res) {
        DirectConfig cfgCopy;
        {
            std::lock_guard lock(mutex);
            cfgCopy = directCfg;
        }
        if (!cfgCopy.enabled || cfgCopy.token.empty()) {
            replyError(res, "Direct Network is disabled.", 403);
            return http::Server::HandlerResponse::Handled;
        }
        auto host = r.get_header_value("Host");
        if (r.has_header("Tailscale-Funnel-Request") || host.empty()) {
            replyError(res, "Direct connection required.", 403);
            return http::Server::HandlerResponse::Handled;
        }
        const bool isHTTPS = false;
        const std::string origin = "http://" + host;
        const std::string peer = directPeerIP(r);

        if (r.method == "GET" && !r.path.starts_with("/api/") && r.has_param("token")) {
            const auto now = Clock::now();
            const auto queryToken = r.get_param_value("token");
            int authOutcome = 0; // 0 = wrong, 1 = ok, 2 = rate limited
            std::string matchedToken;
            {
                std::lock_guard lock(mutex);
                auto& list = authFailures[peer];
                std::erase_if(list, [&](const auto& t) { return now - t >= std::chrono::seconds(60); });
                if (list.size() >= 5) {
                    authOutcome = 2;
                } else if (constantTimeEqual(queryToken, directCfg.token)) {
                    authFailures.erase(peer);
                    matchedToken = directCfg.token;
                    authOutcome = 1;
                } else {
                    list.push_back(now);
                    authOutcome = 0;
                }
            }
            if (authOutcome == 2) {
                replyAuthError(res, "Too many failed attempts. Try again in a minute.", 429);
                return http::Server::HandlerResponse::Handled;
            }
            if (authOutcome == 1) {
                if (r.path == "/" || r.path == "/index.html" || r.path.starts_with("/display/")) {
                    res.set_header("Cache-Control", "no-store");
                    res.set_header("Set-Cookie", makeDirectCookie(matchedToken, isHTTPS));
                    res.set_header("Referrer-Policy", "no-referrer");
                    return http::Server::HandlerResponse::Unhandled;
                }
                std::string safeLoc = "/";
                if (r.path.size() > 1 && r.path.starts_with("/") && !r.path.starts_with("//") &&
                    r.path.find('\\') == std::string::npos) {
                    safeLoc = r.path;
                }
                res.status = 302;
                res.set_header("Location", safeLoc);
                res.set_header("Cache-Control", "no-store");
                res.set_header("Set-Cookie", makeDirectCookie(matchedToken, isHTTPS));
                res.set_header("X-Frame-Options", "DENY");
                res.set_content("", "text/plain");
                return http::Server::HandlerResponse::Handled;
            }
        }

        if (r.path == "/api/auth" && r.method == "POST") {
            if (!originMatches(r.get_header_value("Origin"), origin)) {
                replyError(res, "Open this action from TailRemote.", 403);
                return http::Server::HandlerResponse::Handled;
            }
            if (!checkBodyLimit(r, res)) {
                return http::Server::HandlerResponse::Handled;
            }
            return http::Server::HandlerResponse::Unhandled;
        }

        if (r.path == "/api/direct" || r.path == "/api/settings" || r.path == "/api/peers") {
            replyError(res, "Local access required.", 403);
            return http::Server::HandlerResponse::Handled;
        }

        if (r.path.starts_with("/api/")) {
            if (!isDirectCookieValid(r, cfgCopy.token)) {
                replyAuthError(res, "Authentication required.", 401);
                return http::Server::HandlerResponse::Handled;
            }
            if (r.method != "GET" && r.method != "HEAD") {
                if (!originMatches(r.get_header_value("Origin"), origin)) {
                    replyError(res, "Open this action from TailRemote.", 403);
                    return http::Server::HandlerResponse::Handled;
                }
                if (!checkBodyLimit(r, res)) {
                    return http::Server::HandlerResponse::Handled;
                }
            }
        }
        return http::Server::HandlerResponse::Unhandled;
    });

    srv.Post("/api/auth", [&](const Req& r, Res& res) {
        const auto now = Clock::now();
        const std::string peer = directPeerIP(r);
        auto bodyDoc = JsonDoc::parse(r.body);
        auto body = bodyDoc.root();
        const bool validBody = body.isObject() && body["token"].isString();
        std::string candidate = validBody ? trim(body.str("token")) : std::string{};
        int authOutcome = 0; // 0 = wrong, 1 = ok, 2 = rate limited, 3 = bad body
        std::string matchedToken;
        {
            std::lock_guard lock(mutex);
            auto& list = authFailures[peer];
            std::erase_if(list, [&](const auto& t) { return now - t >= std::chrono::seconds(60); });
            if (list.size() >= 5) {
                authOutcome = 2;
            } else if (!validBody) {
                if (list.empty()) authFailures.erase(peer);
                authOutcome = 3;
            } else if (constantTimeEqual(candidate, directCfg.token)) {
                authFailures.erase(peer);
                matchedToken = directCfg.token;
                authOutcome = 1;
            } else {
                list.push_back(now);
                authOutcome = 0;
            }
        }
        if (authOutcome == 2) {
            replyAuthError(res, "Too many failed attempts. Try again in a minute.", 429);
            return;
        }
        if (authOutcome == 3) {
            replyAuthError(res, "Enter the passcode to connect.", 400);
            return;
        }
        if (authOutcome == 0) {
            replyAuthError(res, "Incorrect passcode.", 401);
            return;
        }
        res.set_header("Set-Cookie", makeDirectCookie(matchedToken, false));
        auto okDoc = MutJsonDoc::object();
        okDoc.root().set("ok", true);
        reply(res, okDoc, 200);
    });
}

void expireAuthFailures(std::mutex& mutex, AuthFailures& authFailures) {
    const auto now = Clock::now();
    std::lock_guard lock(mutex);
    for (auto it = authFailures.begin(); it != authFailures.end();) {
        std::erase_if(it->second, [&](const auto& t) { return now - t >= std::chrono::seconds(60); });
        if (it->second.empty()) it = authFailures.erase(it);
        else ++it;
    }
}
} // namespace tv::host_detail
