#include "VirtualDisplay.h"
#include "HttpClient.h"
#include "I18n.h"
#include "ProtectedFs.h"
#include <bcrypt.h>
#include <wincrypt.h>
#include <softpub.h>
#include <wintrust.h>
#include "WinFs.h"
#include <windows.h>
#include <shellapi.h>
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

std::string computeFileSha256(const std::wstring& filePath) {
    HANDLE f = CreateFileW(filePath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (f == INVALID_HANDLE_VALUE) return {};

    BCRYPT_ALG_HANDLE hAlg = nullptr;
    BCRYPT_HASH_HANDLE hHash = nullptr;
    if (BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0) {
        CloseHandle(f);
        return {};
    }

    DWORD hashObjSize = 0, cbData = 0, hashLen = 0;
    bool ok = (BCryptGetProperty(hAlg, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&hashObjSize), sizeof(hashObjSize), &cbData, 0) == 0) &&
              (BCryptGetProperty(hAlg, BCRYPT_HASH_LENGTH, reinterpret_cast<PUCHAR>(&hashLen), sizeof(hashLen), &cbData, 0) == 0);
    std::vector<uint8_t> hashObj(hashObjSize);
    std::vector<uint8_t> digest(hashLen);

    if (ok && BCryptCreateHash(hAlg, &hHash, hashObj.data(), hashObjSize, nullptr, 0, 0) == 0) {
        char buf[65536];
        for (;;) {
            DWORD got = 0;
            if (!ReadFile(f, buf, sizeof(buf), &got, nullptr)) {
                ok = false;
                break;
            }
            if (got == 0) break;
            if (BCryptHashData(hHash, reinterpret_cast<PUCHAR>(buf), got, 0) != 0) {
                ok = false;
                break;
            }
        }
        if (ok) ok = (BCryptFinishHash(hHash, digest.data(), hashLen, 0) == 0);
    } else {
        ok = false;
    }
    CloseHandle(f);

    if (hHash) BCryptDestroyHash(hHash);
    if (hAlg) BCryptCloseAlgorithmProvider(hAlg, 0);
    if (!ok || digest.size() != 32) return {};

    static constexpr char hex[] = "0123456789abcdef";
    std::string out;
    out.reserve(64);
    for (uint8_t b : digest) {
        out.push_back(hex[b >> 4]);
        out.push_back(hex[b & 0x0f]);
    }
    return out;
}

long verifyAuthenticodeSignature(const std::wstring& filePath) {
    auto verifyWithFlags = [&](DWORD provFlags) -> LONG {
        WINTRUST_FILE_INFO fileInfo{};
        fileInfo.cbStruct = sizeof(fileInfo);
        fileInfo.pcwszFilePath = filePath.c_str();

        WINTRUST_DATA wt{};
        wt.cbStruct = sizeof(wt);
        wt.dwUIChoice = WTD_UI_NONE;
        wt.fdwRevocationChecks = WTD_REVOKE_NONE;
        wt.dwUnionChoice = WTD_CHOICE_FILE;
        wt.pFile = &fileInfo;
        wt.dwStateAction = WTD_STATEACTION_VERIFY;
        wt.dwProvFlags = provFlags;

        GUID action = WINTRUST_ACTION_GENERIC_VERIFY_V2;
        LONG status = WinVerifyTrust(static_cast<HWND>(INVALID_HANDLE_VALUE), &action, &wt);

        wt.dwStateAction = WTD_STATEACTION_CLOSE;
        WinVerifyTrust(static_cast<HWND>(INVALID_HANDLE_VALUE), &action, &wt);
        return status;
    };

    // Verify signature without WTD_SAFER_FLAG; try cache-only first, then allow AIA/root retrieval.
    LONG status = verifyWithFlags(WTD_CACHE_ONLY_URL_RETRIEVAL);
    if (status == CERT_E_UNTRUSTEDROOT || status == CERT_E_CHAINING) {
        status = verifyWithFlags(0);
    }
    return status;
}

bool httpDownloadFile(const std::wstring& url, const std::wstring& dest, std::string& error) {
    return tv::http::downloadFile(url, dest, error, L"TailRemote-VDD/1.0", 64ULL * 1024ULL * 1024ULL, 10000, 15000);
}

std::wstring findFileRecursive(const std::wstring& root, const wchar_t* filename) {
    std::wstring found;
    fs::forEachRecursive(root, [&](const fs::DirEntry& entry) {
        if (entry.isRegularFile() && !entry.isReparsePoint() && _wcsicmp(entry.name.c_str(), filename) == 0) {
            found = entry.path;
            return false;
        }
        return true;
    });
    return found;
}

} // namespace

DriverSpec pinnedDriverSpec() {
    return {
        "26.12.3",
        {
            "https://github.com/VirtualDrivers/Virtual-Display-Driver/releases/download/26.12.3/VirtualDisplayDriver-x64.Driver.Only.zip",
        },
        "9238068c6288e05445381e7bfb111d71e1a554d44f5f9293d5156d181c83c066"
    };
}

namespace detail {
bool extractAndVerifyDriverZip(const std::wstring& zipPath,
                               const std::wstring& extractDir,
                               std::wstring& driverDirOut,
                               std::string& errorOut,
                               std::string& detailOut) {
    driverDirOut.clear();
    if (zipPath.empty() || fs::isPathOrAncestorReparsePoint(zipPath) || !fs::isRegularFile(zipPath)) {
        errorOut = "Driver package path is invalid.";
        return false;
    }

    const std::string expectedSha = toLowerAscii(pinnedDriverSpec().sha256);
    const std::string actualSha = computeFileSha256(zipPath);
    if (actualSha.empty() || toLowerAscii(actualSha) != expectedSha) {
        errorOut = "Driver SHA-256 verification failed.";
        return false;
    }

    fs::removeAll(extractDir);
    if (!fs::createDirectories(extractDir) || fs::isPathOrAncestorReparsePoint(extractDir)) {
        errorOut = "Failed to prepare Virtual Display Driver staging folder.";
        return false;
    }

    wchar_t sysDir[MAX_PATH]{};
    GetSystemDirectoryW(sysDir, ARRAYSIZE(sysDir));
    const auto tarExe = fs::join(sysDir, L"tar.exe");
    DWORD tarExit = 1;
    if (!runHiddenProcess(tarExe,
                          L"\"" + tarExe + L"\" -xf \"" + zipPath + L"\" -C \"" + extractDir + L"\"",
                          30000, &tarExit) ||
        tarExit != 0) {
        fs::removeAll(extractDir);
        errorOut = "Failed to extract Virtual Display Driver archive.";
        return false;
    }

    if (fs::hasReparsePointInTree(extractDir)) {
        fs::removeAll(extractDir);
        errorOut = "Driver package contains unsupported links.";
        return false;
    }

    const auto infPath = findFileRecursive(extractDir, L"MttVDD.inf");
    const auto dllPath = findFileRecursive(extractDir, L"MttVDD.dll");
    const auto catPath = findFileRecursive(extractDir, L"MttVDD.cat");
    if (infPath.empty() || dllPath.empty() || catPath.empty()) {
        fs::removeAll(extractDir);
        errorOut = "Driver package is missing required MttVDD files.";
        return false;
    }

    const std::pair<const std::wstring&, const char*> signedFiles[] = {
        {dllPath, "MttVDD.dll"},
        {catPath, "MttVDD.cat"},
    };
    for (const auto& [path, label] : signedFiles) {
        const long trust = verifyAuthenticodeSignature(path);
        if (trust != ERROR_SUCCESS) {
            fs::removeAll(extractDir);
            const uint32_t code = static_cast<uint32_t>(trust);
            errorOut = policy::formatAuthenticodeFailureError(code);
            detailOut = policy::formatAuthenticodeFailureDetail(label, code);
            OutputDebugStringA((detailOut + "\n").c_str());
            return false;
        }
    }

    driverDirOut = fs::parentPath(infPath);
    return true;
}
} // namespace detail

namespace {
struct PreparedDriver {
    std::wstring workDir;
    std::wstring zipPath;
    std::string error;
    std::string detail;
    bool ok = false;
};

PreparedDriver prepareVerifiedDriverPackage(const std::wstring& stagePrefix,
                                            const std::function<void(const std::string&)>& onStage) {
    PreparedDriver out;
    if (onStage) onStage("downloading");
    const auto spec = pinnedDriverSpec();

    out.workDir = fs::createProtectedStagingDir(L"TailRemoteVDD-" + stagePrefix, isProcessElevated());
    if (out.workDir.empty()) {
        out.error = "Could not prepare Virtual Display Driver staging folder.";
        return out;
    }
    out.zipPath = fs::join(out.workDir, L"VirtualDisplayDriver-" + i18n::toWide(spec.version) + L".zip");

    bool downloaded = false;
    std::string lastErr;
    for (const auto& u : spec.urls) {
        std::string err;
        if (httpDownloadFile(i18n::toWide(u), out.zipPath, err)) {
            downloaded = true;
            break;
        }
        lastErr = err;
    }
    if (!downloaded) {
        fs::removeAll(out.workDir);
        out.error = lastErr.empty() ? "Could not download Virtual Display Driver." : lastErr;
        return out;
    }

    if (onStage) onStage("verifying");
    const auto verifyDir = fs::join(out.workDir, L"verify");
    std::wstring driverDir;
    if (!detail::extractAndVerifyDriverZip(out.zipPath, verifyDir, driverDir, out.error, out.detail)) {
        fs::removeAll(out.workDir);
        return out;
    }
    fs::removeAll(verifyDir);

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
    auto prep = prepareVerifiedDriverPackage(L"silent", nullptr);
    if (!prep.ok) {
        res.error = prep.error;
        res.detail = prep.detail;
        return res;
    }
    int code = detail::runInstallVddDetailed({
        L"--install-vdd",
        prep.zipPath,
        createDisplay ? L"1" : L"0",
        std::to_wstring(policy::virtualPixelSide(initialWidth, false, 640)),
        std::to_wstring(policy::virtualPixelSide(initialHeight, false, 480))
    }, &res.detail);
    fs::removeAll(prep.workDir);
    if (code != 0) {
        const uint32_t ucode = static_cast<uint32_t>(code);
        res.error = policy::formatInstallExitError(ucode);
        if (res.detail.empty()) res.detail = policy::formatInstallExitDetail(ucode);
        OutputDebugStringA((res.detail + "\n").c_str());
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
    auto prep = prepareVerifiedDriverPackage(L"uac", onStage);
    if (!prep.ok) {
        res.error = prep.error;
        res.detail = prep.detail;
        return res;
    }

    if (onStage) onStage("installing");
    wchar_t selfPath[MAX_PATH]{};
    const DWORD length = GetModuleFileNameW(nullptr, selfPath, MAX_PATH);
    if (!length || length >= MAX_PATH) {
        fs::removeAll(prep.workDir);
        res.error = "Cannot locate the CraniBox application.";
        return res;
    }
    const std::wstring hostExe(selfPath, length);

    std::wstring params = L"--cranibox-install-vdd \"" + prep.zipPath + L"\" " +
                          (createDisplay ? L"1 " : L"0 ") +
                          std::to_wstring(policy::virtualPixelSide(initialWidth, false, 640)) + L" " +
                          std::to_wstring(policy::virtualPixelSide(initialHeight, false, 480));

    SHELLEXECUTEINFOW sei{sizeof(sei)};
    sei.fMask = SEE_MASK_NOCLOSEPROCESS;
    sei.hwnd = parentHwnd;
    sei.lpVerb = L"runas";
    sei.lpFile = hostExe.c_str();
    sei.lpParameters = params.c_str();
    sei.nShow = SW_HIDE;

    if (!ShellExecuteExW(&sei)) {
        DWORD err = GetLastError();
        fs::removeAll(prep.workDir);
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
            fs::removeAll(prep.workDir);
            res.error = "Virtual Display Driver installation timed out.";
            return res;
        }
        DWORD code = 1;
        GetExitCodeProcess(sei.hProcess, &code);
        CloseHandle(sei.hProcess);
        fs::removeAll(prep.workDir);
        if (code != 0) {
            res.error = policy::formatInstallExitError(static_cast<uint32_t>(code));
            res.detail = policy::formatInstallExitDetail(static_cast<uint32_t>(code));
            OutputDebugStringA((res.detail + "\n").c_str());
            return res;
        }
    } else {
        fs::removeAll(prep.workDir);
    }
    res.ok = isDriverInstalled();
    if (!res.ok) res.error = "Driver installed, but virtual display adapter was not detected.";
    return res;
}

} // namespace tv::vdd
