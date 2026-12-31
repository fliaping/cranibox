#include <windows.h>
#include <dwmapi.h>
#include "WindowManager.h"
#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>

namespace tv {
namespace {

std::string wideToUtf8(const std::wstring& ws) {
    if (ws.empty()) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()), nullptr, 0, nullptr, nullptr);
    if (len <= 0) return {};
    std::string out(static_cast<size_t>(len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()), out.data(), len, nullptr, nullptr);
    return out;
}

std::string processNameForWindow(HWND hwnd) {
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (!pid) return "Window";
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return "Window";
    wchar_t buf[MAX_PATH * 2]{};
    DWORD len = static_cast<DWORD>(std::size(buf));
    std::string name = "Window";
    if (QueryFullProcessImageNameW(h, 0, buf, &len) && len > 0) {
        std::wstring path(buf, len);
        const size_t slash = path.find_last_of(L"\\/");
        std::wstring base = (slash != std::wstring::npos) ? path.substr(slash + 1) : path;
        const size_t dot = base.find_last_of(L'.');
        if (dot != std::wstring::npos) base = base.substr(0, dot);
        if (!base.empty()) name = wideToUtf8(base);
    }
    CloseHandle(h);
    return name;
}

bool isMovableTopLevelWindow(HWND hwnd) {
    if (!hwnd || !IsWindowVisible(hwnd) || IsIconic(hwnd)) return false;
    if (GetWindow(hwnd, GW_OWNER) != nullptr) return false;

    const LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if ((ex & WS_EX_TOOLWINDOW) != 0) return false;
    if ((ex & WS_EX_NOACTIVATE) != 0) return false;

    DWORD cloaked = 0;
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked != 0) {
        return false;
    }

    wchar_t cls[128]{};
    if (GetClassNameW(hwnd, cls, static_cast<int>(std::size(cls))) > 0) {
        if (std::wcscmp(cls, L"Progman") == 0 ||
            std::wcscmp(cls, L"WorkerW") == 0 ||
            std::wcscmp(cls, L"Shell_TrayWnd") == 0 ||
            std::wcscmp(cls, L"Shell_SecondaryTrayWnd") == 0 ||
            std::wcscmp(cls, L"CraniBoxPrivacyCurtain") == 0) {
            return false;
        }
    }

    const int titleLen = GetWindowTextLengthW(hwnd);
    if (titleLen <= 0) return false;

    RECT r{};
    if (!GetWindowRect(hwnd, &r)) return false;
    if ((r.right - r.left) < 120 || (r.bottom - r.top) < 80) return false;

    return true;
}

const Display* findDisplayByMonitor(const std::vector<Display>& outputs, HMONITOR mon) {
    if (!mon) return nullptr;
    for (const auto& d : outputs) {
        if (d.monitor == mon) return &d;
    }
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (GetMonitorInfoW(mon, &mi)) {
        for (const auto& d : outputs) {
            if (d.bounds.left == mi.rcMonitor.left && d.bounds.top == mi.rcMonitor.top) {
                return &d;
            }
        }
    }
    return outputs.empty() ? nullptr : &outputs.front();
}

const Display* findDisplayById(const std::vector<Display>& outputs, const std::string& id) {
    for (const auto& d : outputs) {
        if (d.id == id) return &d;
    }
    return nullptr;
}

bool placeHwndOnDisplay(HWND hwnd, const Display& target, int cascadeIndex, bool focus) {
    if (!hwnd || !IsWindow(hwnd)) return false;
    RECT work = target.bounds;
    if (target.monitor) {
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (GetMonitorInfoW(target.monitor, &mi)) {
            work = mi.rcWork;
        }
    }
    const int workW = std::max<int>(320, work.right - work.left);
    const int workH = std::max<int>(240, work.bottom - work.top);

    const bool wasMaximized = IsZoomed(hwnd) != FALSE;
    if (wasMaximized) {
        ShowWindow(hwnd, SW_RESTORE);
    }

    RECT cur{};
    int w = std::min(1000, workW);
    int h = std::min(700, workH);
    if (GetWindowRect(hwnd, &cur)) {
        w = std::clamp<int>(cur.right - cur.left, 320, std::max(320, workW - 16));
        h = std::clamp<int>(cur.bottom - cur.top, 240, std::max(240, workH - 16));
    }

    const int workLeft = static_cast<int>(work.left);
    const int workTop = static_cast<int>(work.top);
    const int offset = (cascadeIndex % 6) * 28;
    const int maxX = workLeft + std::max(0, workW - w);
    const int maxY = workTop + std::max(0, workH - h);
    const int x = std::min(maxX, workLeft + std::max(0, (workW - w) / 2) + offset);
    const int y = std::min(maxY, workTop + std::max(0, (workH - h) / 2) + offset);

    const UINT flags = SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED;
    if (!SetWindowPos(hwnd, nullptr, x, y, w, h, flags)) {
        return false;
    }
    if (wasMaximized) {
        ShowWindow(hwnd, SW_MAXIMIZE);
    }
    if (focus) {
        SetForegroundWindow(hwnd);
        BringWindowToTop(hwnd);
    }
    return true;
}

HWND parseHwnd(const std::string& id) {
    if (id.empty()) return nullptr;
    char* end = nullptr;
    const unsigned long long val = std::strtoull(id.c_str(), &end, 10);
    if (!end || *end != '\0' || val == 0) return nullptr;
    return reinterpret_cast<HWND>(static_cast<uintptr_t>(val));
}

} // namespace

std::vector<ManagedWindowInfo> listVisibleWindows(const std::vector<Display>& outputs) {
    struct Ctx {
        const std::vector<Display>* outputs;
        HWND foreground;
        std::vector<ManagedWindowInfo> list;
    } ctx{&outputs, GetForegroundWindow(), {}};

    EnumWindows([](HWND hwnd, LPARAM lp) -> BOOL {
        auto* c = reinterpret_cast<Ctx*>(lp);
        if (c->list.size() >= 40) return FALSE;
        if (!isMovableTopLevelWindow(hwnd)) return TRUE;

        HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
        const Display* disp = findDisplayByMonitor(*c->outputs, mon);
        if (!disp) return TRUE;

        wchar_t titleBuf[256]{};
        const int n = GetWindowTextW(hwnd, titleBuf, static_cast<int>(std::size(titleBuf)));
        if (n <= 0) return TRUE;

        ManagedWindowInfo info;
        info.id = std::to_string(static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(hwnd)));
        info.app = processNameForWindow(hwnd);
        info.title = wideToUtf8(std::wstring(titleBuf, static_cast<size_t>(n)));
        info.displayId = disp->id;
        info.displayName = wideToUtf8(disp->name);
        info.focused = (hwnd == c->foreground);
        c->list.push_back(std::move(info));
        return TRUE;
    }, reinterpret_cast<LPARAM>(&ctx));

    return ctx.list;
}

WindowMoveResult moveWindowToDisplay(const std::vector<Display>& outputs,
                                     const std::string& windowId,
                                     const std::string& targetDisplayId,
                                     bool focus) {
    const Display* target = findDisplayById(outputs, targetDisplayId);
    if (!target) return {0, {}, "Target display not found."};
    HWND hwnd = parseHwnd(windowId);
    if (!hwnd || !IsWindow(hwnd)) return {0, {}, "Window not found."};
    const std::string app = processNameForWindow(hwnd);
    if (!placeHwndOnDisplay(hwnd, *target, 0, focus)) {
        return {0, {}, "Could not move the selected window."};
    }
    return {1, app, {}};
}

WindowMoveResult moveFocusedWindowToDisplay(const std::vector<Display>& outputs,
                                            const std::string& targetDisplayId) {
    const Display* target = findDisplayById(outputs, targetDisplayId);
    if (!target) return {0, {}, "Target display not found."};
    HWND hwnd = GetForegroundWindow();
    if (!hwnd || !isMovableTopLevelWindow(hwnd)) {
        return {0, {}, "Select a movable window."};
    }
    const std::string app = processNameForWindow(hwnd);
    if (!placeHwndOnDisplay(hwnd, *target, 0, true)) {
        return {0, {}, "Could not move the focused window."};
    }
    return {1, app, {}};
}

WindowMoveResult moveAllWindowsToDisplay(const std::vector<Display>& outputs,
                                         const std::string& sourceDisplayId,
                                         const std::string& targetDisplayId) {
    const Display* target = findDisplayById(outputs, targetDisplayId);
    if (!target) return {0, {}, "Target display not found."};
    const auto all = listVisibleWindows(outputs);
    int moved = 0;
    std::string lastApp;
    int idx = 0;
    for (const auto& w : all) {
        if (w.displayId == targetDisplayId) continue;
        if (!sourceDisplayId.empty() && w.displayId != sourceDisplayId) continue;
        HWND hwnd = parseHwnd(w.id);
        if (hwnd && placeHwndOnDisplay(hwnd, *target, idx, idx == 0)) {
            moved++;
            lastApp = w.app;
            idx++;
        }
    }
    return {moved, lastApp, {}};
}

} // namespace tv
