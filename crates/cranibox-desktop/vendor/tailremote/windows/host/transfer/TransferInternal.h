#pragma once
#include <string>

namespace tv::transfer_detail {

// Impersonates the active session user while performing file I/O in user-controlled directories
// when the host worker runs as LocalSystem (--service). No-op in ordinary user mode.
struct SessionUserImpersonation {
    bool impersonating = false;
    bool ok = true;
    std::string error;
    explicit SessionUserImpersonation(bool requireInService = true);
    ~SessionUserImpersonation();
    SessionUserImpersonation(const SessionUserImpersonation&) = delete;
    SessionUserImpersonation& operator=(const SessionUserImpersonation&) = delete;
};

bool clipboardTempDir(std::wstring& out, std::string* err = nullptr);
bool isReparsePoint(const std::wstring& p);
std::string randomToken();

} // namespace tv::transfer_detail
