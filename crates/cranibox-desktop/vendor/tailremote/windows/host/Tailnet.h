#pragma once
#include "Json.h"
#include "WakeOnLAN.h"
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
namespace tv {
enum class TailnetErrKind { None, Transient, Fatal };
enum class ServeRouteState {
    AlreadyConfigured,
    NeedsConfigure,
    PublicFunnel,
    Conflict,
};

inline bool isOwnServeWebEntry(JsonVal webEntry, uint16_t localPort = 17581) {
    if (!webEntry.isObject()) return false;
    auto handlers = webEntry["Handlers"];
    if (!handlers.isObject() || handlers.size() != 1) return false;
    auto rootHandler = handlers["/"];
    if (!rootHandler.isObject()) return false;
    if (rootHandler.contains("Path") || rootHandler.contains("Text")) return false;
    const std::string proxy = rootHandler.str("Proxy");
    const std::string portStr = std::to_string(localPort);
    return proxy == ("http://127.0.0.1:" + portStr) || proxy == ("http://localhost:" + portStr);
}

inline ServeRouteState evaluateServeConfig(
    JsonVal config,
    std::string_view authority,
    uint16_t remotePort = 7443,
    uint16_t localPort = 17581) {
    const std::string portKey = std::to_string(remotePort);
    const std::string portSuffix = ":" + portKey;
    bool publicFunnel = false;
    config["AllowFunnel"].forEachObject([&](std::string_view key, JsonVal val) {
        if (key.ends_with(portSuffix) && val.boolean(false)) publicFunnel = true;
    });
    if (publicFunnel) {
        return ServeRouteState::PublicFunnel;
    }

    auto tcpMap = config["TCP"];
    const bool tcpExists = tcpMap.isObject() && tcpMap.contains(portKey);
    const bool tcpIsHttps = tcpExists && tcpMap[portKey].isObject() && tcpMap[portKey].boolean("HTTPS", false);

    if (tcpExists && !tcpIsHttps) {
        return ServeRouteState::Conflict;
    }

    size_t portWebCount = 0;
    bool hasCurrentAuthority = false;
    bool allPortWebEntriesAreOurs = true;

    config["Web"].forEachObject([&](std::string_view key, JsonVal val) {
        if (!key.ends_with(portSuffix)) return;
        ++portWebCount;
        if (key == authority) hasCurrentAuthority = true;
        if (!isOwnServeWebEntry(val, localPort)) allPortWebEntriesAreOurs = false;
    });

    if (portWebCount == 0) {
        return tcpExists ? ServeRouteState::Conflict : ServeRouteState::NeedsConfigure;
    }
    if (!allPortWebEntriesAreOurs) {
        return ServeRouteState::Conflict;
    }
    if (tcpIsHttps && hasCurrentAuthority) {
        return ServeRouteState::AlreadyConfigured;
    }
    return ServeRouteState::NeedsConfigure;
}

inline std::wstring tailscaleCliFromServiceBinaryPath(std::wstring_view binaryPath) {
    auto isSpace = [](wchar_t c) { return c == L' ' || c == L'\t'; };
    auto isSep = [](wchar_t c) { return c == L'\\' || c == L'/'; };
    auto isAsciiAlpha = [](wchar_t c) {
        return (c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z');
    };
    auto eqAsciiNoCase = [](std::wstring_view a, std::wstring_view b) {
        if (a.size() != b.size()) return false;
        for (size_t i = 0; i < a.size(); ++i) {
            wchar_t ca = a[i];
            wchar_t cb = b[i];
            if (ca >= L'A' && ca <= L'Z') ca = static_cast<wchar_t>(ca - L'A' + L'a');
            if (cb >= L'A' && cb <= L'Z') cb = static_cast<wchar_t>(cb - L'A' + L'a');
            if (ca != cb) return false;
        }
        return true;
    };

    while (!binaryPath.empty() && isSpace(binaryPath.front())) binaryPath.remove_prefix(1);
    if (binaryPath.empty()) return {};

    std::wstring_view exePath;
    if (binaryPath.front() == L'"') {
        const size_t close = binaryPath.find(L'"', 1);
        if (close == std::wstring_view::npos) return {};
        if (close + 1 < binaryPath.size() && !isSpace(binaryPath[close + 1])) return {};
        exePath = binaryPath.substr(1, close - 1);
    } else {
        bool found = false;
        for (size_t i = 0; i + 4 <= binaryPath.size(); ++i) {
            if (eqAsciiNoCase(binaryPath.substr(i, 4), L".exe") &&
                (i + 4 == binaryPath.size() || isSpace(binaryPath[i + 4]))) {
                exePath = binaryPath.substr(0, i + 4);
                found = true;
                break;
            }
        }
        if (!found) return {};
    }

    if (exePath.size() < 4 || exePath.find(L'"') != std::wstring_view::npos) return {};
    if (!isAsciiAlpha(exePath[0]) || exePath[1] != L':' || !isSep(exePath[2])) return {};

    const size_t slash = exePath.find_last_of(L"\\/");
    if (slash == std::wstring_view::npos) return {};
    if (!eqAsciiNoCase(exePath.substr(slash + 1), L"tailscaled.exe")) return {};

    std::wstring out(exePath.substr(0, slash + 1));
    out.append(L"tailscale.exe");
    return out;
}

// Matches Tailscale util/dnsname/dnsname.go (SanitizeHostname / SanitizeLabel):
// https://github.com/tailscale/tailscale/blob/main/util/dnsname/dnsname.go
inline std::string sanitizeTailscaleHostname(std::string_view hostname) {
    auto trimSuffix = [&](std::string_view suffix) {
        if (hostname.size() >= suffix.size() &&
            hostname.substr(hostname.size() - suffix.size()) == suffix) {
            hostname.remove_suffix(suffix.size());
        }
    };
    trimSuffix(".local");
    trimSuffix(".localdomain");
    trimSuffix(".lan");

    auto isAlnum = [](unsigned char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
    };
    auto isSeparator = [](unsigned char c) {
        return c == ' ' || c == '.' || c == '@' || c == '_';
    };
    auto toLower = [](unsigned char c) -> char {
        return static_cast<char>((c >= 'A' && c <= 'Z') ? (c + 32) : c);
    };

    size_t start = 0;
    size_t end = hostname.size() > 63 ? 63 : hostname.size();
    while (start < end && !isAlnum(static_cast<unsigned char>(hostname[start]))) ++start;
    while (start < end && !isAlnum(static_cast<unsigned char>(hostname[end - 1]))) --end;
    if (start >= end) return {};

    std::string out;
    out.reserve(end - start);
    for (size_t i = start; i < end; ++i) {
        const unsigned char c = static_cast<unsigned char>(hostname[i]);
        const bool boundary = (i == start) || (i == end - 1);
        if (!boundary && isSeparator(c)) {
            out.push_back('-');
        } else if (isAlnum(c) || c == '-') {
            out.push_back(toLower(c));
        }
    }
    return out;
}

inline std::string firstDNSLabel(std::string_view dnsName) {
    while (!dnsName.empty() && (dnsName.front() == ' ' || dnsName.front() == '\t' ||
                                dnsName.front() == '\r' || dnsName.front() == '\n')) {
        dnsName.remove_prefix(1);
    }
    while (!dnsName.empty() && (dnsName.back() == ' ' || dnsName.back() == '\t' ||
                                dnsName.back() == '\r' || dnsName.back() == '\n' ||
                                dnsName.back() == '.')) {
        dnsName.remove_suffix(1);
    }
    while (!dnsName.empty() && dnsName.front() == '.') {
        dnsName.remove_prefix(1);
    }
    if (dnsName.empty()) return {};
    const size_t dot = dnsName.find('.');
    std::string_view label = (dot == std::string_view::npos) ? dnsName : dnsName.substr(0, dot);
    std::string out;
    out.reserve(label.size());
    for (unsigned char c : label) {
        out.push_back(static_cast<char>((c >= 'A' && c <= 'Z') ? (c + 32) : c));
    }
    return out;
}

inline bool isUsableDisplayName(std::string_view name) {
    bool hasNonSpace = false;
    for (unsigned char c : name) {
        if (c < 0x20 || c == 0x7F) return false;
        if (c != 0x20) hasNonSpace = true;
    }
    return hasNonSpace;
}

inline bool matchesSanitizedHostname(std::string_view dnsLabel, std::string_view sanitized) {
    if (dnsLabel.empty() || sanitized.empty()) return false;
    if (dnsLabel == sanitized) return true;
    if (dnsLabel.size() <= sanitized.size() + 1) return false;
    if (dnsLabel.substr(0, sanitized.size()) != sanitized) return false;
    if (dnsLabel[sanitized.size()] != '-') return false;
    for (size_t i = sanitized.size() + 1; i < dnsLabel.size(); ++i) {
        if (dnsLabel[i] < '0' || dnsLabel[i] > '9') return false;
    }
    return true;
}

inline std::string resolvePeerDisplayName(
    std::string_view hostName,
    std::string_view dnsName,
    std::string_view tailscaleHostName = {}) {
    const std::string dnsLabel = firstDNSLabel(dnsName);
    const std::string_view primary = isUsableDisplayName(hostName) ? hostName : std::string_view{};
    const std::string_view fallbackHost = isUsableDisplayName(tailscaleHostName) ? tailscaleHostName : std::string_view{};
    const std::string_view candidate = !primary.empty() ? primary : fallbackHost;

    if (dnsLabel.empty()) {
        return !candidate.empty() ? std::string(candidate) : std::string(dnsName);
    }
    if (!candidate.empty()) {
        if (matchesSanitizedHostname(dnsLabel, sanitizeTailscaleHostname(candidate))) {
            return std::string(candidate);
        }
        if (!fallbackHost.empty() && fallbackHost != candidate &&
            matchesSanitizedHostname(dnsLabel, sanitizeTailscaleHostname(fallbackHost))) {
            return std::string(candidate);
        }
    }
    return dnsLabel;
}

bool isTailscaleInstalled();
bool tailscale(std::wstring args, std::string& out, std::string& err, TailnetErrKind* kindOut = nullptr);
struct TailnetPeer {
    std::string id, name, hostName, dns, os, curAddr, peerRelay, relay, url, deviceType, lastSeen;
    bool online = true;
    bool active = false;
    bool available = true;
    bool viewing = false;
    std::optional<int> latencyMs;
    std::string networkPath;
    std::vector<std::string> ips;
    std::vector<LanInterface> lan;

    static std::string trimPathField(const std::string& s) {
        const size_t a = s.find_first_not_of(" \t\r\n");
        if (a == std::string::npos) return {};
        const size_t b = s.find_last_not_of(" \t\r\n");
        return s.substr(a, b - a + 1);
    }

    std::string networkPathValue() const {
        if (!trimPathField(curAddr).empty()) return "direct";
        if (!trimPathField(peerRelay).empty()) return "peer-relay";
        if (auto r = trimPathField(relay); !r.empty()) return "relay:" + r;
        return {};
    }

    std::string activeNetworkPath() const {
        auto path = networkPathValue();
        return (!active && path.rfind("relay:", 0) == 0) ? std::string{} : path;
    }
};
inline std::vector<std::string> orderCandidateIps(const std::vector<std::string>& ips) {
    std::vector<std::string> v4;
    std::vector<std::string> v6;
    auto pushUnique = [](std::vector<std::string>& dst, const std::string& ip) {
        for (const auto& existing : dst) {
            if (existing == ip) return;
        }
        dst.push_back(ip);
    };
    for (const auto& ip : ips) {
        if (ip.empty()) continue;
        if (ip.find(':') == std::string::npos) {
            pushUnique(v4, ip);
        } else {
            pushUnique(v6, ip);
        }
    }
    v4.insert(v4.end(), v6.begin(), v6.end());
    return v4;
}

struct Tailnet {
    std::string authority, ip, error;
    std::vector<std::string> selfIps;
    std::vector<std::string> certDomains;
    std::vector<TailnetPeer> peers;

    std::vector<std::string> candidateIps() const {
        auto ordered = orderCandidateIps(selfIps);
        if (!ordered.empty()) return ordered;
        if (!ip.empty()) return {ip};
        return {};
    }
};
struct TailnetResult {
    Tailnet net;
    TailnetErrKind errKind = TailnetErrKind::None;
    std::string error;
    bool ok() const { return errKind == TailnetErrKind::None; }
};
TailnetResult readTailnet();
std::vector<TailnetPeer> availableDesktops(const std::vector<TailnetPeer>& peers);
class PeerCache {
public:
    explicit PeerCache(std::chrono::milliseconds ttl = std::chrono::seconds(5));
    ~PeerCache();
    void setTtl(std::chrono::milliseconds ttl);
    std::vector<TailnetPeer> get(const std::vector<TailnetPeer>& nodes, bool refresh = false);
    std::vector<TailnetPeer> getFresh(const std::vector<TailnetPeer>& nodes);
private:
    std::vector<TailnetPeer> get(const std::vector<TailnetPeer>& nodes, bool refresh, bool wait);
    void run();
    std::mutex mu_;
    std::condition_variable cv_;
    std::chrono::milliseconds ttl_;
    std::atomic_bool stopping_{false};
    bool requested_ = false, ready_ = false;
    std::chrono::steady_clock::time_point refreshed_{};
    std::vector<TailnetPeer> nodes_, peers_;
    std::thread worker_;
};
bool reverseActive(const std::string& dns, bool switchDirection);
std::string deviceName();
std::string deviceType();
bool launchAtLogin();
void ensureDefaultLaunchAtLogin();
std::string resolvedLanguage();
std::string skippedUpdateVersion();
bool saveSettings(JsonVal, std::string* err = nullptr);
bool configureServe(const Tailnet&, std::string& err, TailnetErrKind* kindOut = nullptr);

template <class RunTailscale>
inline bool configureServeWith(const Tailnet& net, std::string& err, TailnetErrKind* kindOut, RunTailscale&& runTailscale) {
    if (kindOut) *kindOut = TailnetErrKind::None;
    std::string raw;
    if (!runTailscale(L"serve status --json", raw, err, kindOut)) return false;
    auto configDoc = JsonDoc::parse(raw);
    if (!configDoc.isObject()) {
        if (kindOut) *kindOut = TailnetErrKind::Transient;
        err = "Invalid Tailscale Serve status";
        return false;
    }
    auto failFatal = [&](const char* msg) {
        if (kindOut) *kindOut = TailnetErrKind::Fatal;
        err = msg;
        return false;
    };
    switch (evaluateServeConfig(configDoc.root(), net.authority)) {
        case ServeRouteState::AlreadyConfigured:
            return true;
        case ServeRouteState::PublicFunnel:
            return failFatal("Port 7443 has public Funnel access enabled");
        case ServeRouteState::Conflict:
            return failFatal("Tailscale port 7443 already serves a different application.");
        case ServeRouteState::NeedsConfigure:
            break;
    }
    if (net.certDomains.empty())
        return failFatal("Enable MagicDNS and HTTPS Certificates in your Tailscale Admin Console (https://login.tailscale.com/admin/dns).");
    std::string ignored;
    return runTailscale(L"serve --bg --https=7443 http://127.0.0.1:17581", ignored, err, kindOut);
}

std::wstring executableDirectory();
} // namespace tv
