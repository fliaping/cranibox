#include "PrivacyScreen.h"
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <vector>

#ifndef WDA_EXCLUDEFROMCAPTURE
#define WDA_EXCLUDEFROMCAPTURE 0x00000011
#endif

namespace tv {
namespace {
constexpr wchar_t kCurtainClass[] = L"CraniBoxPrivacyCurtain";
constexpr UINT kMsgApply = WM_APP + 101;
constexpr UINT kMsgShutdown = WM_APP + 102;
constexpr int kHotkeyCtrlAltEsc = 1;
constexpr int kHotkeyCtrlAltShiftP = 2;

struct CurtainContext {
    std::vector<HWND> windows;
    bool active = false;
    std::atomic_bool* enabledFlag = nullptr;
    HWND hotkeyOwner = nullptr;

    void destroyAll() {
        if (hotkeyOwner) {
            UnregisterHotKey(hotkeyOwner, kHotkeyCtrlAltEsc);
            UnregisterHotKey(hotkeyOwner, kHotkeyCtrlAltShiftP);
            hotkeyOwner = nullptr;
        }
        for (HWND hwnd : windows) {
            if (IsWindow(hwnd)) {
                DestroyWindow(hwnd);
            }
        }
        windows.clear();
        active = false;
        if (enabledFlag) enabledFlag->store(false, std::memory_order_release);
    }
};

BOOL CALLBACK collectMonitorRect(HMONITOR, HDC, LPRECT rect, LPARAM user) {
    auto* rects = reinterpret_cast<std::vector<RECT>*>(user);
    if (rect && rect->right > rect->left && rect->bottom > rect->top) {
        rects->push_back(*rect);
    }
    return TRUE;
}

bool createCurtains(CurtainContext& ctx, std::string* errOut) {
    ctx.destroyAll();
    std::vector<RECT> monitors;
    EnumDisplayMonitors(nullptr, nullptr, collectMonitorRect, reinterpret_cast<LPARAM>(&monitors));
    if (monitors.empty()) {
        RECT fallback{
            GetSystemMetrics(SM_XVIRTUALSCREEN),
            GetSystemMetrics(SM_YVIRTUALSCREEN),
            GetSystemMetrics(SM_XVIRTUALSCREEN) + GetSystemMetrics(SM_CXVIRTUALSCREEN),
            GetSystemMetrics(SM_YVIRTUALSCREEN) + GetSystemMetrics(SM_CYVIRTUALSCREEN),
        };
        if (fallback.right > fallback.left && fallback.bottom > fallback.top) {
            monitors.push_back(fallback);
        }
    }
    if (monitors.empty()) {
        if (errOut) *errOut = "No active display monitors available.";
        return false;
    }

    HINSTANCE hinst = GetModuleHandleW(nullptr);
    const DWORD exStyle = WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_TRANSPARENT | WS_EX_LAYERED | WS_EX_NOACTIVATE;
    const DWORD style = WS_POPUP;

    for (const RECT& r : monitors) {
        HWND hwnd = CreateWindowExW(
            exStyle,
            kCurtainClass,
            L"",
            style,
            r.left,
            r.top,
            r.right - r.left,
            r.bottom - r.top,
            nullptr,
            nullptr,
            hinst,
            &ctx
        );
        if (!hwnd) {
            ctx.destroyAll();
            if (errOut) *errOut = "Failed to create privacy curtain window.";
            return false;
        }
        SetLayeredWindowAttributes(hwnd, 0, 255, LWA_ALPHA);
        if (!SetWindowDisplayAffinity(hwnd, WDA_EXCLUDEFROMCAPTURE)) {
            DestroyWindow(hwnd);
            ctx.destroyAll();
            if (errOut) *errOut = "Privacy screen requires Windows 10 2004 or later (WDA_EXCLUDEFROMCAPTURE unavailable).";
            return false;
        }
        SetWindowPos(hwnd, HWND_TOPMOST, r.left, r.top, r.right - r.left, r.bottom - r.top,
                     SWP_NOACTIVATE | SWP_SHOWWINDOW);
        ctx.windows.push_back(hwnd);
    }

    if (!ctx.windows.empty()) {
        HWND owner = ctx.windows.front();
        RegisterHotKey(owner, kHotkeyCtrlAltEsc, MOD_CONTROL | MOD_ALT, VK_ESCAPE);
        RegisterHotKey(owner, kHotkeyCtrlAltShiftP, MOD_CONTROL | MOD_ALT | MOD_SHIFT, 'P');
        ctx.hotkeyOwner = owner;
    }
    ctx.active = true;
    if (ctx.enabledFlag) ctx.enabledFlag->store(true, std::memory_order_release);
    return true;
}

LRESULT CALLBACK curtainWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        return TRUE;
    }
    auto* ctx = reinterpret_cast<CurtainContext*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;
    case WM_NCHITTEST:
        return HTTRANSPARENT;
    case WM_ERASEBKGND: {
        RECT rc{};
        GetClientRect(hwnd, &rc);
        FillRect(reinterpret_cast<HDC>(wParam), &rc, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
        return 1;
    }
    case WM_HOTKEY:
        if (ctx && (wParam == kHotkeyCtrlAltEsc || wParam == kHotkeyCtrlAltShiftP)) {
            ctx->destroyAll();
        }
        return 0;
    case WM_DISPLAYCHANGE:
        if (ctx && ctx->active && !ctx->windows.empty() && hwnd == ctx->windows.front()) {
            std::string ignored;
            createCurtains(*ctx, &ignored);
        }
        return 0;
    default:
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

void registerCurtainClassOnce() {
    static std::once_flag once;
    std::call_once(once, [] {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = curtainWndProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
        wc.lpszClassName = kCurtainClass;
        RegisterClassExW(&wc);
    });
}
} // namespace

PrivacyScreen::~PrivacyScreen() {
    shutdown();
}

bool PrivacyScreen::isSupported() const {
    return true;
}

void PrivacyScreen::ensureThreadLocked(std::unique_lock<std::mutex>& lock) {
    if (thread_.joinable() || stopping_) return;
    threadReady_ = false;
    thread_ = std::thread([this] { threadMain(); });
    cv_.wait(lock, [this] { return threadReady_ || stopping_; });
}

bool PrivacyScreen::setEnabled(bool enabled, std::string* errOut) {
    std::unique_lock lock(mu_);
    if (stopping_) {
        if (errOut) *errOut = "Privacy screen is shutting down.";
        return false;
    }
    if (!enabled && !thread_.joinable()) {
        enabled_.store(false, std::memory_order_release);
        return true;
    }
    ensureThreadLocked(lock);
    if (!threadReady_ || threadId_ == 0) {
        if (errOut) *errOut = "Privacy screen UI thread unavailable.";
        return false;
    }
    desiredEnabled_ = enabled;
    const uint64_t seq = ++pendingSeq_;
    PostThreadMessageW(threadId_, kMsgApply, 0, 0);
    cv_.wait(lock, [this, seq] { return completedSeq_ >= seq || stopping_; });
    if (errOut && !lastOk_) *errOut = lastError_;
    return lastOk_;
}

void PrivacyScreen::shutdown() {
    std::thread toJoin;
    {
        std::unique_lock lock(mu_);
        stopping_ = true;
        desiredEnabled_ = false;
        if (threadId_ != 0) {
            PostThreadMessageW(threadId_, kMsgShutdown, 0, 0);
        }
        cv_.notify_all();
        toJoin = std::move(thread_);
    }
    if (toJoin.joinable()) {
        toJoin.join();
    }
    enabled_.store(false, std::memory_order_release);
}

void PrivacyScreen::threadMain() {
    registerCurtainClassOnce();
    MSG msg{};
    // Force message queue creation before signaling readiness.
    PeekMessageW(&msg, nullptr, WM_USER, WM_USER, PM_NOREMOVE);
    {
        std::lock_guard lock(mu_);
        threadId_ = GetCurrentThreadId();
        threadReady_ = true;
    }
    cv_.notify_all();

    CurtainContext ctx;
    ctx.enabledFlag = &enabled_;

    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (msg.hwnd == nullptr && msg.message == kMsgApply) {
            bool target = false;
            uint64_t seq = 0;
            {
                std::lock_guard lock(mu_);
                target = desiredEnabled_;
                seq = pendingSeq_;
            }
            std::string err;
            bool ok = true;
            if (target) {
                ok = createCurtains(ctx, &err);
            } else {
                ctx.destroyAll();
            }
            {
                std::lock_guard lock(mu_);
                lastOk_ = ok;
                lastError_ = std::move(err);
                completedSeq_ = seq;
            }
            cv_.notify_all();
            continue;
        }
        if (msg.hwnd == nullptr && msg.message == kMsgShutdown) {
            ctx.destroyAll();
            break;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    ctx.destroyAll();
    {
        std::lock_guard lock(mu_);
        threadId_ = 0;
        threadReady_ = false;
    }
    cv_.notify_all();
}

} // namespace tv
