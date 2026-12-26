#include "VirtualDisplay.h"
#include "HttpClient.h"
#include "I18n.h"
#include "updater/Updater.h"
#include "WinFs.h"
#include <windows.h>
#include <shellapi.h>
#include "Json.h"
#include <algorithm>
#include <cctype>
#include <utility>

#include "VirtualDisplayInternal.h"

namespace tv::vdd {
using detail::runHiddenProcess;
namespace detail {
bool runHiddenProcess(const std::wstring& exe, const std::wstring& cmdLine, DWORD timeoutMs, DWORD* exitCodeOut) {
    std::wstring mutableCmd = cmdLine;
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(exe.empty() ? nullptr : exe.c_str(), mutableCmd.data(), nullptr, nullptr, FALSE,
                        CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi))
        return false;
    DWORD wait = WaitForSingleObject(pi.hProcess, timeoutMs);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    if (exitCodeOut) *exitCodeOut = code;
    return wait == WAIT_OBJECT_0;
}

} // namespace detail

namespace {
std::string toLowerAscii(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

bool isValidSha256Hex(const std::string& s) {
    if (s.size() != 64) return false;
    for (unsigned char c : s) if (!std::isxdigit(c)) return false;
    return true;
}

DriverSpec pinnedSpec() {
    return {
        "26.12.3",
        {
            "https://github.com/VirtualDrivers/Virtual-Display-Driver/releases/download/26.12.3/VirtualDisplayDriver-x64.Driver.Only.zip",
            "https://dl.tailremote.com/drivers/vdd/26.12.3/VirtualDisplayDriver-x64.Driver.Only.zip"
        },
        "9238068c6288e05445381e7bfb111d71e1a554d44f5f9293d5156d181c83c066"
    };
}

std::string driverPlatformKey() {
    return "windows-x64-vdd";
}

bool httpGetString(const std::wstring& url, std::string& out, int timeoutMs) {
    std::string err;
    return tv::http::getString(url, out, err, L"TailRemote-VDD/1.0", nullptr, 2 * 1024 * 1024, timeoutMs, timeoutMs);
}

bool httpDownloadFile(const std::wstring& url, const std::wstring& dest, std::string& error) {
    return tv::http::downloadFile(url, dest, error, L"TailRemote-VDD/1.0", 64ULL * 1024ULL * 1024ULL, 10000, 15000);
}

std::wstring findFileRecursive(const std::wstring& root, const wchar_t* filename) {
    std::wstring found;
    fs::forEachRecursive(root, [&](const fs::DirEntry& entry) {
        if (entry.isRegularFile() && _wcsicmp(entry.name.c_str(), filename) == 0) {
            found = entry.path;
            return false;
        }
        return true;
    });
    return found;
}

} // namespace

DriverSpec resolveDriverSpec() {
    auto spec = pinnedSpec();
    std::string body;
    if (httpGetString(updater::kManifestUrl, body, 3000)) {
        auto doc = JsonDoc::parse(body);
        const auto key = driverPlatformKey();
        if (auto d = doc["drivers"][key]; d.isObject()) {
            std::vector<std::string> urls;
            d["urls"].forEachArray([&](JsonVal u) {
                if (u.isString()) {
                    auto s = u.str();
                    if (!s.empty()) urls.push_back(std::move(s));
                }
            });
            std::string sha = d.str("sha256");
            if (!urls.empty() && isValidSha256Hex(sha)) {
                spec.version = d.str("version", spec.version);
                spec.urls = std::move(urls);
                spec.sha256 = toLowerAscii(std::move(sha));
            }
        }
    }
    return spec;
}

namespace {
struct PreparedDriver {
    std::wstring stageDir;
    std::wstring driverDir;
    std::string error;
    bool ok = false;
};

PreparedDriver prepareVerifiedDriverPackage(const std::wstring& stagePrefix,
                                            const std::function<void(const std::string&)>& onStage) {
    PreparedDriver out;
    if (onStage) onStage("downloading");
    auto spec = resolveDriverSpec();

    auto workDir = fs::join(fs::tempDirectory(), L"TailRemoteVDD");
    auto zipPath = fs::join(workDir, L"VirtualDisplayDriver-" + i18n::toWide(spec.version) + L".zip");
    out.stageDir = fs::join(workDir, stagePrefix + std::to_wstring(GetCurrentProcessId()));
    fs::createDirectories(workDir);

    bool downloaded = false;
    std::string lastErr;
    for (const auto& u : spec.urls) {
        std::string err;
        if (httpDownloadFile(i18n::toWide(u), zipPath, err)) {
            downloaded = true;
            break;
        }
        lastErr = err;
    }
    if (!downloaded) {
        out.error = lastErr.empty() ? "Could not download Virtual Display Driver." : lastErr;
        return out;
    }

    if (onStage) onStage("verifying");
    std::string actualSha = updater::computeFileSha256(zipPath);
    if (actualSha.empty() || toLowerAscii(actualSha) != toLowerAscii(spec.sha256)) {
        fs::removePath(zipPath);
        out.error = "Driver SHA-256 verification failed.";
        return out;
    }

    fs::removeAll(out.stageDir);
    fs::createDirectories(out.stageDir);
    wchar_t sysDir[MAX_PATH]{};
    GetSystemDirectoryW(sysDir, ARRAYSIZE(sysDir));
    auto tarExe = fs::join(sysDir, L"tar.exe");
    DWORD tarExit = 1;
    if (!runHiddenProcess(tarExe,
                          L"\"" + tarExe + L"\" -xf \"" + zipPath + L"\" -C \"" + out.stageDir + L"\"",
                          30000, &tarExit) ||
        tarExit != 0) {
        fs::removeAll(out.stageDir);
        out.error = "Failed to extract Virtual Display Driver archive.";
        return out;
    }

    auto infPath = findFileRecursive(out.stageDir, L"MttVDD.inf");
    auto dllPath = findFileRecursive(out.stageDir, L"MttVDD.dll");
    auto catPath = findFileRecursive(out.stageDir, L"MttVDD.cat");
    if (infPath.empty() || dllPath.empty() || catPath.empty()) {
        fs::removeAll(out.stageDir);
        out.error = "Driver package is missing required MttVDD files.";
        return out;
    }
    if (!updater::isAuthenticodeSigned(dllPath) || !updater::isAuthenticodeSigned(catPath)) {
        fs::removeAll(out.stageDir);
        out.error = "Virtual Display Driver Authenticode signature check failed.";
        return out;
    }

    out.driverDir = fs::parentPath(infPath);
    out.ok = true;
    return out;
}
} // namespace

InstallResult downloadAndInstallDriverSilent(int initialWidth, int initialHeight, bool createDisplay) {
    InstallResult res;
    if (!isProcessElevated()) {
        res.error = "Administrator privileges required.";
        return res;
    }
    auto prep = prepareVerifiedDriverPackage(L"stage-silent-", nullptr);
    if (!prep.ok) {
        res.error = prep.error;
        return res;
    }
    int code = runInstallVdd({
        L"--install-vdd",
        prep.driverDir,
        createDisplay ? L"1" : L"0",
        std::to_wstring(std::clamp(initialWidth, 640, 5120)),
        std::to_wstring(std::clamp(initialHeight, 480, 2880))
    });
    fs::removeAll(prep.stageDir);
    if (code != 0) {
        res.error = (code == 6)
            ? "Virtual Display Driver installed, but failed to apply the requested display mode."
            : "Virtual Display Driver installation failed (code " + std::to_string(code) + ").";
        return res;
    }
    res.ok = isDriverInstalled();
    if (!res.ok) res.error = "Driver installed, but virtual display adapter was not detected.";
    return res;
}

InstallResult downloadAndInstallDriver(HWND parentHwnd,
                                       int initialWidth,
                                       int initialHeight,
                                       bool createDisplay,
                                       const std::function<void(const std::string&)>& onStage) {
    InstallResult res;
    auto prep = prepareVerifiedDriverPackage(L"stage-", onStage);
    if (!prep.ok) {
        res.error = prep.error;
        return res;
    }

    if (onStage) onStage("installing");
    wchar_t selfPath[MAX_PATH]{};
    GetModuleFileNameW(nullptr, selfPath, MAX_PATH);
    auto hostExe = fs::join(fs::parentPath(selfPath), L"TailRemote.exe");
    if (!fs::exists(hostExe)) {
        fs::removeAll(prep.stageDir);
        res.error = "TailRemote.exe not found next to panel.";
        return res;
    }

    std::wstring params = L"--install-vdd \"" + prep.driverDir + L"\" " +
                          (createDisplay ? L"1 " : L"0 ") +
                          std::to_wstring(std::clamp(initialWidth, 640, 5120)) + L" " +
                          std::to_wstring(std::clamp(initialHeight, 480, 2880));

    SHELLEXECUTEINFOW sei{sizeof(sei)};
    sei.fMask = SEE_MASK_NOCLOSEPROCESS;
    sei.hwnd = parentHwnd;
    sei.lpVerb = L"runas";
    sei.lpFile = hostExe.c_str();
    sei.lpParameters = params.c_str();
    sei.nShow = SW_HIDE;

    if (!ShellExecuteExW(&sei)) {
        DWORD err = GetLastError();
        fs::removeAll(prep.stageDir);
        if (err == ERROR_CANCELLED) {
            res.cancelled = true;
            res.error = "Administrator approval was cancelled.";
        } else {
            res.error = "Failed to launch elevated driver installer (error " + std::to_string(err) + ").";
        }
        return res;
    }
    if (sei.hProcess) {
        DWORD wait = WaitForSingleObject(sei.hProcess, 60000);
        if (wait == WAIT_TIMEOUT) {
            CloseHandle(sei.hProcess);
            res.error = "Virtual Display Driver installation timed out.";
            return res;
        }
        DWORD code = 1;
        GetExitCodeProcess(sei.hProcess, &code);
        CloseHandle(sei.hProcess);
        fs::removeAll(prep.stageDir);
        if (code != 0) {
            res.error = "Virtual Display Driver installation failed (code " + std::to_string(code) + ").";
            return res;
        }
    }
    res.ok = isDriverInstalled();
    if (!res.ok) res.error = "Driver installed, but virtual display adapter was not detected.";
    return res;
}

} // namespace tv::vdd
