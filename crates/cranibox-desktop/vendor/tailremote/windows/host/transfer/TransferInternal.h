#pragma once
#include <windows.h>
#include <shellapi.h>
#include <string>
#include <string_view>
#include <vector>

namespace tv::transfer_detail {

bool isLocalSystemProcess(bool& out, std::string* err = nullptr);
HANDLE querySessionUserToken();

struct SessionUserImpersonation {
    bool impersonating = false;
    bool ok = true;
    std::string error;
    explicit SessionUserImpersonation(bool requireInService = true);
    ~SessionUserImpersonation();
    SessionUserImpersonation(const SessionUserImpersonation&) = delete;
    SessionUserImpersonation& operator=(const SessionUserImpersonation&) = delete;
};

enum class ClipboardTextStatus { Empty, Ok, TooLarge };
ClipboardTextStatus decodeBoundedUtf16ToUtf8(const wchar_t* wptr, size_t maxWchars,
                                             size_t maxUtf8Bytes, std::string& out);
bool isValidUtf8NoNul(std::string_view utf8);
void extractDropPaths(HDROP drop, std::vector<std::wstring>& out, UINT maxEntries = 64);

enum class ClipboardInspectionKind {
    Empty,
    Concealed,
    Files,
    Text,
    Rich,
    OpaqueFormats,
};

struct ClipboardInspection {
    ClipboardInspectionKind kind = ClipboardInspectionKind::Empty;
    std::vector<std::wstring> paths;
    std::string text;
};

bool isConcealedClipboard();
bool htmlContainsMedia(std::string_view html);
bool isSafeClipboardProbeDesktop();
ClipboardTextStatus readBoundedClipboardText(HANDLE h, std::string& out);
ClipboardInspection inspectOpenClipboard();

enum class UserClipboardProbeKind {
    None,
    Files,
    Text,
    Rich,
};

struct UserClipboardProbeResult {
    UserClipboardProbeKind kind = UserClipboardProbeKind::None;
    std::vector<std::wstring> paths;
    std::string text;
};

constexpr size_t kMaxFileProbePayloadBytes = 256u * 1024u;
constexpr size_t kMaxClipboardFileProbeEntries = 64u;
constexpr DWORD kClipboardProbeTimeoutMs = 1500u;

bool encodeClipboardTextProbePayload(std::string_view utf8Text, std::string& outPayload);
bool encodeClipboardFilesProbePayload(const std::vector<std::wstring>& paths, std::string& outPayload);
bool parseUserClipboardProbeOutput(DWORD exitCode, std::string_view payload,
                                   bool payloadOverflowed, UserClipboardProbeResult& out);
bool readBoundedPipeWithDeadline(HANDLE rPipe, HANDLE proc, DWORD timeoutMs,
                                 size_t maxBytes, std::string& outPayload,
                                 bool& outOverflowed, DWORD& outExitCode);
UserClipboardProbeResult readUserSessionClipboard();

bool clipboardTempDir(std::wstring& out, std::string* err = nullptr);
bool isReparsePoint(const std::wstring& p);
bool normalizeCanonicalDirectoryPath(std::wstring_view finalPath, std::wstring& outCanonical);
std::string randomToken();

} // namespace tv::transfer_detail
