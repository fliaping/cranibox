#include "SettingsStore.h"
#include "WinFs.h"
#include <windows.h>
#include <aclapi.h>
#include <sddl.h>
#include <shlobj.h>
#include <wtsapi32.h>
#include <mutex>

namespace tv::settings {
namespace {

std::mutex gSettingsMutex;

bool isRunningAsSystem() {
    SID_IDENTIFIER_AUTHORITY ntAuth = SECURITY_NT_AUTHORITY;
    PSID sysSid = nullptr;
    if (!AllocateAndInitializeSid(&ntAuth, 1, SECURITY_LOCAL_SYSTEM_RID, 0, 0, 0, 0, 0, 0, 0, &sysSid))
        return false;
    BOOL isMember = FALSE;
    CheckTokenMembership(nullptr, sysSid, &isMember);
    FreeSid(sysSid);
    return isMember != FALSE;
}

std::wstring knownFolderPath(REFKNOWNFOLDERID id, HANDLE token = nullptr) {
    PWSTR p = nullptr;
    HRESULT hr = SHGetKnownFolderPath(id, 0, token, &p);
    if (FAILED(hr) || !p)
        return {};
    std::wstring dir(p);
    CoTaskMemFree(p);
    return fs::join(fs::join(dir, L"TailRemote"), L"settings.json");
}

// Resolves the logged-in user's LocalAppData settings path even when running as SYSTEM
// (used for one-time migration into ProgramData).
std::wstring legacyUserSettingsPath() {
    if (!isRunningAsSystem()) {
        return knownFolderPath(FOLDERID_LocalAppData, nullptr);
    }
    HANDLE userToken = nullptr;
    DWORD sessionId = WTSGetActiveConsoleSessionId();
    if (sessionId != 0xFFFFFFFF && WTSQueryUserToken(sessionId, &userToken)) {
        auto path = knownFolderPath(FOLDERID_LocalAppData, userToken);
        CloseHandle(userToken);
        return path;
    }
    return {};
}

void ensureSharedMachineDirAcl(const std::wstring& dir) {
    PSECURITY_DESCRIPTOR sd = nullptr;
    // Grant Full Control to SYSTEM & Administrators, and Read/Write/Modify to Authenticated Users
    // so both the SYSTEM service host and user-mode host share one canonical ProgramData config.
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
            L"D:(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;0x1301bf;;;AU)", SDDL_REVISION_1, &sd, nullptr)) {
        return;
    }
    PACL dacl = nullptr;
    BOOL present = FALSE, defaulted = FALSE;
    if (GetSecurityDescriptorDacl(sd, &present, &dacl, &defaulted) && present && dacl) {
        std::wstring pathStr = dir;
        SetNamedSecurityInfoW(pathStr.data(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, dacl, nullptr);
    }
    LocalFree(sd);
}

std::wstring resolveSettingsPath() {
    return knownFolderPath(FOLDERID_ProgramData, nullptr);
}

std::string readFileBytes(const std::wstring& path) {
    if (path.empty()) return {};
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return {};
    LARGE_INTEGER sz{};
    std::string out;
    if (GetFileSizeEx(f, &sz) && sz.QuadPart > 0 && sz.QuadPart <= 16 * 1024 * 1024) {
        out.resize(static_cast<size_t>(sz.QuadPart));
        size_t done = 0;
        while (done < out.size()) {
            DWORD got = 0;
            DWORD want = static_cast<DWORD>(std::min<size_t>(out.size() - done, 1024u * 1024u));
            if (!ReadFile(f, out.data() + done, want, &got, nullptr) || got == 0) {
                out.resize(done);
                break;
            }
            done += got;
        }
    }
    CloseHandle(f);
    return out;
}

std::string readSettingsBytes(const std::wstring& primary) {
    auto text = readFileBytes(primary);
    if (!text.empty()) return text;
    // One-time read fallback when migrating an older LocalAppData config into ProgramData.
    return readFileBytes(legacyUserSettingsPath());
}

} // namespace

JsonDoc read() {
    std::lock_guard lock(gSettingsMutex);
    auto text = readSettingsBytes(resolveSettingsPath());
    auto doc = JsonDoc::parse(text);
    if (doc.isObject()) return doc;
    return JsonDoc::parse("{}");
}

bool update(const std::function<void(MutJsonVal)>& mutate, std::string* err) {
    std::lock_guard lock(gSettingsMutex);
    auto path = resolveSettingsPath();
    if (path.empty()) {
        if (err) *err = "Could not resolve settings directory";
        return false;
    }
    auto parent = fs::parentPath(path);
    bool created = false;
    fs::createDirectories(parent, &created);
    if (created || isRunningAsSystem()) {
        ensureSharedMachineDirAcl(parent);
    }
    auto doc = MutJsonDoc::parseObjectOrEmpty(readSettingsBytes(path));
    mutate(doc.root());
    std::wstring tmp = path + L"." + std::to_wstring(GetCurrentProcessId()) + L"." + std::to_wstring(GetCurrentThreadId()) + L".tmp";
    {
        std::string payload = doc.dump(true);
        payload.push_back('\n');
        HANDLE f = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (f == INVALID_HANDLE_VALUE) {
            if (err) *err = "Could not write settings file";
            return false;
        }
        size_t done = 0;
        bool ok = true;
        while (done < payload.size()) {
            DWORD written = 0;
            DWORD want = static_cast<DWORD>(std::min<size_t>(payload.size() - done, 1024u * 1024u));
            if (!WriteFile(f, payload.data() + done, want, &written, nullptr) || written == 0) {
                ok = false;
                break;
            }
            done += written;
        }
        CloseHandle(f);
        if (!ok) {
            fs::removePath(tmp);
            if (err) *err = "Could not flush settings file";
            return false;
        }
    }
    if (!MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        fs::removePath(tmp);
        if (err) *err = "Could not replace settings file";
        return false;
    }
    return true;
}

} // namespace tv::settings
