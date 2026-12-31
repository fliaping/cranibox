#pragma once
#include "DirectTls.h"
#include "SmallContainers.h"
#include <chrono>
#include <string>
#include <vector>

namespace tv::host_detail {
struct DirectAuth {
    using Clock = std::chrono::steady_clock;
    struct Credential {
        std::string id, name, platform, digest, cookieDigest;
    };
    struct Grant {
        std::string credentialId, sessionId;
        bool once = false, secure = false;
    };
    struct Pair {
        std::string request, peer, name, platform, decision;
        Clock::time_point expiry;
        bool secure = false;
    };
    http::DirectTls tls;
    std::wstring credentialsPath;
    std::vector<Credential> trusted;
    std::vector<std::string> denied;
    FlatMap<std::string, Grant> grants;
    Pair pair;
    Clock::time_point traySeen{};
    DWORD trayPid = 0;

    bool load(const std::wstring& dir);
    bool save() const;
    bool bind(const std::string& owner, const std::string& sessionId);
    void end(const std::string& owner, const std::string& sessionId);
    void resetSessions();
};
}
