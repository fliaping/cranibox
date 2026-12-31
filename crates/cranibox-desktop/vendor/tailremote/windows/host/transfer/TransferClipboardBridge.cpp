#include "Transfer.h"
#include "TransferInternal.h"
#include "media/DesktopSync.h"
#include "I18n.h"
#include <algorithm>
#include <cctype>
#include <climits>
#include <cstring>
#include <cwchar>
#include <vector>

namespace tv {
namespace transfer_detail {

namespace {

constexpr size_t kTextProbeHeaderBytes = 4u;
constexpr size_t kMaxTextProbePayloadBytes = kTextProbeHeaderBytes + Transfer::kMaxClipboardTextBytes;

bool writeAllHandle(HANDLE handle, const char* data, size_t len) {
    if (!handle || handle == INVALID_HANDLE_VALUE) return false;
    size_t offset = 0;
    while (offset < len) {
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(len - offset, 64u * 1024u));
        DWORD written = 0;
        if (!WriteFile(handle, data + offset, chunk, &written, nullptr) || written == 0) {
            return false;
        }
        offset += written;
    }
    return true;
}

} // namespace

bool isSafeClipboardProbeDesktop() {
    const auto desktop = checkThreadInputDesktop();
    return desktop.lastError == ERROR_SUCCESS &&
           (desktop.attachedToInput || desktop.mismatch) &&
           !desktop.isSecure &&
           !isCurrentProcessSessionLocked();
}

bool isValidUtf8NoNul(std::string_view utf8) {
    if (utf8.empty()) return true;
    if (utf8.size() > static_cast<size_t>(INT_MAX)) return false;
    if (utf8.find('\0') != std::string_view::npos) return false;
    return MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0) > 0;
}

ClipboardTextStatus decodeBoundedUtf16ToUtf8(const wchar_t* wptr, size_t maxWchars,
                                             size_t maxUtf8Bytes, std::string& out) {
    out.clear();
    if (!wptr || maxWchars == 0) return ClipboardTextStatus::Empty;
    const size_t scanLimit = std::min<size_t>(maxWchars, maxUtf8Bytes + 1);
    const size_t wlen = wcsnlen(wptr, scanLimit);
    if (wlen == 0) return ClipboardTextStatus::Empty;
    if (wlen > maxUtf8Bytes) return ClipboardTextStatus::TooLarge;
    if (wlen == maxWchars) return ClipboardTextStatus::Empty;
    const int utf8Len = WideCharToMultiByte(
        CP_UTF8, WC_ERR_INVALID_CHARS, wptr, static_cast<int>(wlen), nullptr, 0, nullptr, nullptr);
    if (utf8Len <= 0) return ClipboardTextStatus::Empty;
    if (static_cast<size_t>(utf8Len) > maxUtf8Bytes) return ClipboardTextStatus::TooLarge;
    out.resize(static_cast<size_t>(utf8Len));
    const int written = WideCharToMultiByte(
        CP_UTF8, WC_ERR_INVALID_CHARS, wptr, static_cast<int>(wlen), out.data(), utf8Len, nullptr, nullptr);
    if (written != utf8Len) {
        out.clear();
        return ClipboardTextStatus::Empty;
    }
    return ClipboardTextStatus::Ok;
}

bool isConcealedClipboard() {
    static const UINT kFmtExclude = RegisterClipboardFormatW(L"ExcludeClipboardContentFromMonitorProcessing");
    if (kFmtExclude != 0 && IsClipboardFormatAvailable(kFmtExclude)) {
        return true;
    }
    static const UINT kFmtCanHistory = RegisterClipboardFormatW(L"CanIncludeInClipboardHistory");
    if (kFmtCanHistory != 0 && IsClipboardFormatAvailable(kFmtCanHistory)) {
        if (HANDLE h = GetClipboardData(kFmtCanHistory)) {
            if (GlobalSize(h) >= sizeof(DWORD)) {
                if (const auto* val = static_cast<const DWORD*>(GlobalLock(h))) {
                    const DWORD allowed = *val;
                    GlobalUnlock(h);
                    if (allowed == 0) return true;
                }
            }
        }
    }
    return false;
}

ClipboardTextStatus readBoundedClipboardText(HANDLE h, std::string& out) {
    out.clear();
    if (!h) return ClipboardTextStatus::Empty;
    const size_t maxWchars = static_cast<size_t>(GlobalSize(h)) / sizeof(wchar_t);
    const auto* wptr = static_cast<const wchar_t*>(GlobalLock(h));
    if (!wptr) return ClipboardTextStatus::Empty;
    struct UnlockGuard { HANDLE h; ~UnlockGuard() { GlobalUnlock(h); } } unlock{h};
    return decodeBoundedUtf16ToUtf8(wptr, maxWchars, Transfer::kMaxClipboardTextBytes, out);
}

bool htmlContainsMedia(std::string_view html) {
    std::string lower;
    lower.reserve(html.size());
    for (unsigned char c : html) {
        lower.push_back(static_cast<char>(std::tolower(c)));
    }
    if (lower.find("data:image/") != std::string::npos) return true;
    static constexpr std::string_view kTags[] = {
        "<img", "<svg", "<picture", "<canvas", "<video", "<object"
    };
    for (auto tag : kTags) {
        size_t pos = 0;
        while ((pos = lower.find(tag, pos)) != std::string::npos) {
            size_t end = pos + tag.size();
            if (end >= lower.size()) return true;
            unsigned char next = static_cast<unsigned char>(lower[end]);
            if (!std::isalnum(next) && next != '_' && next != '-') return true;
            pos = end;
        }
    }
    return false;
}

ClipboardInspection inspectOpenClipboard() {
    ClipboardInspection out;
    if (isConcealedClipboard()) {
        out.kind = ClipboardInspectionKind::Concealed;
        return out;
    }

    if (IsClipboardFormatAvailable(CF_HDROP)) {
        if (HANDLE h = GetClipboardData(CF_HDROP)) {
            extractDropPaths(static_cast<HDROP>(h), out.paths, static_cast<UINT>(kMaxClipboardFileProbeEntries));
        }
        out.kind = out.paths.empty() ? ClipboardInspectionKind::OpaqueFormats : ClipboardInspectionKind::Files;
        return out;
    }

    static const UINT kFmtPng = RegisterClipboardFormatW(L"PNG");
    static const UINT kFmtJfif = RegisterClipboardFormatW(L"JFIF");
    static const UINT kFmtGif = RegisterClipboardFormatW(L"GIF");
    static const UINT kFmtImagePng = RegisterClipboardFormatW(L"image/png");
    static const UINT kFmtImageJpeg = RegisterClipboardFormatW(L"image/jpeg");
    static const UINT kFmtHtml = RegisterClipboardFormatW(L"HTML Format");

    const bool hasImage =
        IsClipboardFormatAvailable(CF_DIB) ||
        IsClipboardFormatAvailable(CF_DIBV5) ||
        IsClipboardFormatAvailable(CF_BITMAP) ||
        IsClipboardFormatAvailable(CF_ENHMETAFILE) ||
        (kFmtPng != 0 && IsClipboardFormatAvailable(kFmtPng)) ||
        (kFmtJfif != 0 && IsClipboardFormatAvailable(kFmtJfif)) ||
        (kFmtGif != 0 && IsClipboardFormatAvailable(kFmtGif)) ||
        (kFmtImagePng != 0 && IsClipboardFormatAvailable(kFmtImagePng)) ||
        (kFmtImageJpeg != 0 && IsClipboardFormatAvailable(kFmtImageJpeg));
    if (hasImage) {
        out.kind = ClipboardInspectionKind::Rich;
        return out;
    }

    if (kFmtHtml != 0 && IsClipboardFormatAvailable(kFmtHtml)) {
        if (HANDLE h = GetClipboardData(kFmtHtml)) {
            const SIZE_T maxBytes = GlobalSize(h);
            if (maxBytes > 0) {
                if (const auto* ptr = static_cast<const char*>(GlobalLock(h))) {
                    const size_t len = strnlen(ptr, std::min<size_t>(maxBytes, Transfer::kMaxClipboardTextBytes));
                    const bool htmlHasMedia =
                        (len == Transfer::kMaxClipboardTextBytes) || htmlContainsMedia(std::string_view(ptr, len));
                    GlobalUnlock(h);
                    if (htmlHasMedia) {
                        out.kind = ClipboardInspectionKind::Rich;
                        return out;
                    }
                }
            }
        }
    }

    if (IsClipboardFormatAvailable(CF_UNICODETEXT)) {
        const auto status = readBoundedClipboardText(GetClipboardData(CF_UNICODETEXT), out.text);
        if (status == ClipboardTextStatus::TooLarge) {
            out.text.clear();
            out.kind = ClipboardInspectionKind::Rich;
            return out;
        }
        if (status == ClipboardTextStatus::Ok && !out.text.empty()) {
            out.kind = ClipboardInspectionKind::Text;
            return out;
        }
    }

    if (CountClipboardFormats() > 0) {
        out.kind = ClipboardInspectionKind::OpaqueFormats;
    }
    return out;
}

void extractDropPaths(HDROP drop, std::vector<std::wstring>& out, UINT maxEntries) {
    const UINT count = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
    const UINT scanCount = std::min(count, maxEntries);
    out.reserve(scanCount);
    for (UINT i = 0; i < scanCount; ++i) {
        const UINT len = DragQueryFileW(drop, i, nullptr, 0);
        if (len == 0 || len >= 32768) continue;
        std::wstring pathBuf(len + 1, L'\0');
        if (!DragQueryFileW(drop, i, pathBuf.data(), len + 1)) continue;
        pathBuf.resize(len);
        out.push_back(std::move(pathBuf));
    }
}

bool encodeClipboardTextProbePayload(std::string_view utf8Text, std::string& outPayload) {
    outPayload.clear();
    if (utf8Text.empty() || utf8Text.size() > Transfer::kMaxClipboardTextBytes) return false;
    if (!isValidUtf8NoNul(utf8Text)) return false;
    const uint32_t len = static_cast<uint32_t>(utf8Text.size());
    outPayload.reserve(kTextProbeHeaderBytes + utf8Text.size());
    outPayload.push_back(static_cast<char>(len & 0xFFu));
    outPayload.push_back(static_cast<char>((len >> 8) & 0xFFu));
    outPayload.push_back(static_cast<char>((len >> 16) & 0xFFu));
    outPayload.push_back(static_cast<char>((len >> 24) & 0xFFu));
    outPayload.append(utf8Text.data(), utf8Text.size());
    return true;
}

bool encodeClipboardFilesProbePayload(const std::vector<std::wstring>& paths, std::string& outPayload) {
    outPayload.clear();
    size_t count = 0;
    for (const auto& p : paths) {
        if (count >= kMaxClipboardFileProbeEntries) return false;
        std::string u8 = i18n::toUtf8(p);
        if (u8.empty() || !isValidUtf8NoNul(u8)) continue;
        bool hasCtrl = false;
        for (unsigned char c : u8) {
            if (c < 0x20 || c == 0x7F) { hasCtrl = true; break; }
        }
        if (hasCtrl) continue;
        if (outPayload.size() + u8.size() + 1 > kMaxFileProbePayloadBytes) {
            outPayload.clear();
            return false;
        }
        outPayload.append(u8);
        outPayload.push_back('\n');
        ++count;
    }
    return count > 0;
}

bool parseUserClipboardProbeOutput(DWORD exitCode, std::string_view payload,
                                   bool payloadOverflowed, UserClipboardProbeResult& out) {
    out = {};
    if (payloadOverflowed) return false;
    if (exitCode == 1) {
        return false;
    }
    if (exitCode == 2) {
        if (!payload.empty()) return false;
        out.kind = UserClipboardProbeKind::Rich;
        return true;
    }
    if (exitCode == 0) {
        if (payload.empty() || payload.size() > kMaxFileProbePayloadBytes || payload.back() != '\n') {
            return false;
        }
        std::vector<std::wstring> paths;
        size_t pos = 0;
        while (pos < payload.size()) {
            const size_t nl = payload.find('\n', pos);
            if (nl == std::string_view::npos) return false;
            std::string_view line = payload.substr(pos, nl - pos);
            pos = nl + 1;
            if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
            if (line.empty()) continue;
            if (paths.size() >= kMaxClipboardFileProbeEntries) return false;
            for (unsigned char c : line) {
                if (c < 0x20 || c == 0x7F) return false;
            }
            if (!isValidUtf8NoNul(line)) return false;
            std::wstring wide = i18n::toWide(line);
            if (wide.empty() || wide.size() >= 32768) return false;
            paths.push_back(std::move(wide));
        }
        if (paths.empty()) return false;
        out.kind = UserClipboardProbeKind::Files;
        out.paths = std::move(paths);
        return true;
    }
    if (exitCode == 3) {
        if (payload.size() < kTextProbeHeaderBytes) return false;
        const uint32_t declaredLen =
            static_cast<uint32_t>(static_cast<unsigned char>(payload[0])) |
            (static_cast<uint32_t>(static_cast<unsigned char>(payload[1])) << 8) |
            (static_cast<uint32_t>(static_cast<unsigned char>(payload[2])) << 16) |
            (static_cast<uint32_t>(static_cast<unsigned char>(payload[3])) << 24);
        if (declaredLen == 0 || declaredLen > Transfer::kMaxClipboardTextBytes) return false;
        if (payload.size() != kTextProbeHeaderBytes + static_cast<size_t>(declaredLen)) return false;
        std::string_view textView = payload.substr(kTextProbeHeaderBytes, declaredLen);
        if (!isValidUtf8NoNul(textView)) return false;
        out.kind = UserClipboardProbeKind::Text;
        out.text.assign(textView.data(), textView.size());
        return true;
    }
    return false;
}

bool readBoundedPipeWithDeadline(HANDLE rPipe, HANDLE proc, DWORD timeoutMs,
                                 size_t maxBytes, std::string& outPayload,
                                 bool& outOverflowed, DWORD& outExitCode) {
    outPayload.clear();
    outOverflowed = false;
    outExitCode = 1;
    const ULONGLONG deadline = GetTickCount64() + timeoutMs;
    bool pipeClosed = false;
    bool exited = false;
    std::vector<char> buf(64u * 1024u);

    auto drainAvailable = [&]() {
        while (!pipeClosed && !outOverflowed && GetTickCount64() < deadline) {
            DWORD avail = 0;
            if (!PeekNamedPipe(rPipe, nullptr, 0, nullptr, &avail, nullptr)) {
                const DWORD err = GetLastError();
                if (err == ERROR_BROKEN_PIPE || err == ERROR_PIPE_NOT_CONNECTED) {
                    pipeClosed = true;
                }
                break;
            }
            if (avail == 0) break;
            DWORD got = 0;
            const DWORD want = static_cast<DWORD>(std::min<size_t>(avail, buf.size()));
            if (!ReadFile(rPipe, buf.data(), want, &got, nullptr) || got == 0) {
                pipeClosed = true;
                break;
            }
            if (outPayload.size() + got > maxBytes) {
                outOverflowed = true;
                outPayload.clear();
                break;
            }
            outPayload.append(buf.data(), got);
        }
    };

    while (GetTickCount64() < deadline) {
        drainAvailable();
        if (outOverflowed) {
            TerminateProcess(proc, 1);
            WaitForSingleObject(proc, 500);
            return false;
        }
        const ULONGLONG now = GetTickCount64();
        const DWORD waitSlice = pipeClosed
            ? static_cast<DWORD>(now < deadline ? std::min<ULONGLONG>(deadline - now, 50u) : 0u)
            : 1u;
        if (WaitForSingleObject(proc, waitSlice) == WAIT_OBJECT_0) {
            exited = true;
            break;
        }
    }
    if (!exited) {
        TerminateProcess(proc, 1);
        WaitForSingleObject(proc, 500);
        outPayload.clear();
        return false;
    }
    drainAvailable();
    if (outOverflowed) {
        outPayload.clear();
        return false;
    }
    if (!pipeClosed) {
        DWORD remAvail = 0;
        if (PeekNamedPipe(rPipe, nullptr, 0, nullptr, &remAvail, nullptr) && remAvail > 0) {
            outPayload.clear();
            return false;
        }
    }
    if (!GetExitCodeProcess(proc, &outExitCode)) {
        outPayload.clear();
        return false;
    }
    return true;
}

UserClipboardProbeResult readUserSessionClipboard() {
    UserClipboardProbeResult result;
    HANDLE userTok = querySessionUserToken();
    if (!userTok) return result;
    struct HandleGuard { HANDLE h = nullptr; ~HandleGuard() { if (h) CloseHandle(h); } };
    HandleGuard tokGuard{userTok};

    std::wstring exePath(MAX_PATH, L'\0');
    for (;;) {
        const DWORD n = GetModuleFileNameW(nullptr, exePath.data(), static_cast<DWORD>(exePath.size()));
        if (n == 0) return result;
        if (n < exePath.size()) { exePath.resize(n); break; }
        if (exePath.size() >= 32768) return result;
        exePath.resize(exePath.size() * 2);
    }

    SECURITY_ATTRIBUTES pipeSa{sizeof(pipeSa), nullptr, TRUE};
    HANDLE rPipe = nullptr, wPipe = nullptr;
    if (!CreatePipe(&rPipe, &wPipe, &pipeSa, 64u * 1024u)) return result;
    HandleGuard rGuard{rPipe}, wGuard{wPipe};
    if (!SetHandleInformation(rPipe, HANDLE_FLAG_INHERIT, 0)) return result;

    SIZE_T attrSize = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attrSize);
    if (attrSize == 0) return result;
    std::vector<BYTE> attrBuf(attrSize);
    auto* attrList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attrBuf.data());
    if (!InitializeProcThreadAttributeList(attrList, 1, 0, &attrSize)) return result;
    struct AttrGuard { LPPROC_THREAD_ATTRIBUTE_LIST p; ~AttrGuard() { DeleteProcThreadAttributeList(p); } } attrGuard{attrList};

    HANDLE inheritHandles[1] = {wPipe};
    if (!UpdateProcThreadAttribute(attrList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                   inheritHandles, sizeof(inheritHandles), nullptr, nullptr)) {
        return result;
    }

    std::wstring cmd = L"\"" + exePath + L"\" --read-clipboard-files";
    wchar_t desk[] = L"winsta0\\default";
    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(si);
    si.StartupInfo.lpDesktop = desk;
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.StartupInfo.wShowWindow = SW_HIDE;
    si.StartupInfo.hStdOutput = wPipe;
    si.lpAttributeList = attrList;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessAsUserW(userTok, exePath.c_str(), cmd.data(), nullptr, nullptr, TRUE,
                              CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT, nullptr, nullptr,
                              &si.StartupInfo, &pi)) {
        return result;
    }
    CloseHandle(wPipe);
    wGuard.h = nullptr;
    HandleGuard procGuard{pi.hProcess}, threadGuard{pi.hThread};

    std::string payload;
    bool overflowed = false;
    DWORD exitCode = 1;
    if (!readBoundedPipeWithDeadline(rPipe, pi.hProcess, kClipboardProbeTimeoutMs,
                                     kMaxTextProbePayloadBytes, payload, overflowed, exitCode)) {
        return result;
    }
    UserClipboardProbeResult parsed;
    if (parseUserClipboardProbeOutput(exitCode, payload, overflowed, parsed)) {
        result = std::move(parsed);
    }
    return result;
}

} // namespace transfer_detail

int Transfer::runReadClipboardFilesHelper() {
    if (!transfer_detail::isSafeClipboardProbeDesktop()) return 1;

    transfer_detail::ClipboardInspection inspected;
    {
        bool opened = false;
        for (int i = 0; i < 6; ++i) {
            if (OpenClipboard(nullptr)) { opened = true; break; }
            if (i + 1 < 6) Sleep(10);
        }
        if (!opened) return 1;
        struct ClipGuard { ~ClipGuard() { CloseClipboard(); } } guard;
        inspected = transfer_detail::inspectOpenClipboard();
    }

    HANDLE stdoutHandle = GetStdHandle(STD_OUTPUT_HANDLE);
    switch (inspected.kind) {
        case transfer_detail::ClipboardInspectionKind::Empty:
        case transfer_detail::ClipboardInspectionKind::Concealed:
            return 1;
        case transfer_detail::ClipboardInspectionKind::Rich:
        case transfer_detail::ClipboardInspectionKind::OpaqueFormats:
            return 2;
        case transfer_detail::ClipboardInspectionKind::Files: {
            std::string payload;
            if (!transfer_detail::encodeClipboardFilesProbePayload(inspected.paths, payload)) {
                return 1;
            }
            return transfer_detail::writeAllHandle(stdoutHandle, payload.data(), payload.size()) ? 0 : 1;
        }
        case transfer_detail::ClipboardInspectionKind::Text: {
            std::string payload;
            if (!transfer_detail::encodeClipboardTextProbePayload(inspected.text, payload)) {
                return 1;
            }
            return transfer_detail::writeAllHandle(stdoutHandle, payload.data(), payload.size()) ? 3 : 1;
        }
    }
    return 1;
}

} // namespace tv
