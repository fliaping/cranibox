#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef OEMRESOURCE
#define OEMRESOURCE
#endif
#include <windows.h>
#include <wtsapi32.h>
#include "PrivacyScreen.h"
#include "VirtualDisplay.h"
#include "media/DesktopSync.h"
#include <algorithm>
#include <vector>

#ifndef WDA_EXCLUDEFROMCAPTURE
#define WDA_EXCLUDEFROMCAPTURE 0x00000011
#endif
#ifndef OCR_NORMAL
#define OCR_NORMAL 32512
#define OCR_IBEAM 32513
#define OCR_WAIT 32514
#define OCR_CROSS 32515
#define OCR_UP 32516
#define OCR_SIZENWSE 32642
#define OCR_SIZENESW 32643
#define OCR_SIZEWE 32644
#define OCR_SIZENS 32645
#define OCR_SIZEALL 32646
#define OCR_NO 32648
#define OCR_HAND 32649
#define OCR_APPSTARTING 32650
#endif

namespace tv {
namespace {
constexpr wchar_t kCurtainClass[] = L"CraniBoxPrivacyCurtain";
constexpr UINT kMsgApply = WM_APP + 101;
constexpr UINT kMsgShutdown = WM_APP + 102;
constexpr UINT kMsgEscapeTap = WM_APP + 103;
constexpr UINT kMsgRefresh = WM_APP + 104;
constexpr UINT kMsgLockAndDisable = WM_APP + 105;
constexpr int kHotkeyCtrlAltEsc = 1;
constexpr int kHotkeyCtrlAltShiftP = 2;
constexpr UINT_PTR kTimerLockCheck = 1001;
constexpr UINT_PTR kTimerKeepTopmost = 1002;
constexpr ULONGLONG kLockConfirmTimeoutMs = 3500;
constexpr ULONGLONG kEscapeWindowMs = 1500;

std::atomic<HWND> gEscapeTargetHwnd{nullptr};

LRESULT CALLBACK passiveEscapeHook(int nCode, WPARAM wParam, LPARAM lParam) {
    if (nCode == HC_ACTION && (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN)) {
        const auto* kb = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lParam);
        if (kb && kb->vkCode == VK_ESCAPE) {
            HWND target = gEscapeTargetHwnd.load(std::memory_order_acquire);
            if (target) {
                PostMessageW(target, kMsgEscapeTap, 0, 0);
            }
        }
    }
    // Strictly observational: never block or swallow any local or remote key.
    return CallNextHookEx(nullptr, nCode, wParam, lParam);
}

const wchar_t* exitHintText() {
    const LANGID lang = GetUserDefaultUILanguage();
    if (PRIMARYLANGID(lang) == LANG_CHINESE) {
        const WORD sub = SUBLANGID(lang);
        if (sub == SUBLANG_CHINESE_TRADITIONAL || sub == SUBLANG_CHINESE_HONGKONG || sub == SUBLANG_CHINESE_MACAU) {
            return L"CraniBox \x96B1\x79C1\x87A2\x5E55\x5DF2\x958B\x555F \x00B7 \x6309 Ctrl+Alt+Esc \x6216\x9023\x6309 3 \x6B21 Esc \x9396\x5C4F\x8A8D\x8B49\x9000\x51FA";
        }
        return L"CraniBox \x9690\x79C1\x5C4F\x5DF2\x5F00\x542F \x00B7 \x6309 Ctrl+Alt+Esc \x6216\x8FDE\x6309 3 \x6B21 Esc \x9501\x5C4F\x8BA4\x8BC1\x9000\x51FA";
    }
    return L"CraniBox Privacy Screen Active \x00B7 Press Ctrl+Alt+Esc or Esc \x00D7" L"3 to lock & exit";
}

bool triggerWindowsLockScreen() {
    if (LockWorkStation()) {
        return true;
    }
    // When running as SYSTEM in consoleService mode, impersonate the active console user.
    const DWORD sessionId = WTSGetActiveConsoleSessionId();
    if (sessionId == 0xFFFFFFFF) {
        return false;
    }
    HANDLE userToken = nullptr;
    if (!WTSQueryUserToken(sessionId, &userToken) || !userToken) {
        return false;
    }
    bool locked = false;
    if (ImpersonateLoggedOnUser(userToken)) {
        locked = LockWorkStation() != FALSE;
        RevertToSelf();
    }
    CloseHandle(userToken);
    return locked;
}

bool hideSystemCursors() {
    HINSTANCE hinst = GetModuleHandleW(nullptr);
    static constexpr DWORD kCursorIds[] = {
        OCR_NORMAL,
        OCR_IBEAM,
        OCR_WAIT,
        OCR_CROSS,
        OCR_UP,
        OCR_SIZENWSE,
        OCR_SIZENESW,
        OCR_SIZEWE,
        OCR_SIZENS,
        OCR_SIZEALL,
        OCR_NO,
        OCR_HAND,
        OCR_APPSTARTING,
    };
    BYTE andMask = 0xFF;
    BYTE xorMask = 0x00;
    bool anyReplaced = false;
    for (DWORD id : kCursorIds) {
        HCURSOR blank = CreateCursor(hinst, 0, 0, 1, 1, &andMask, &xorMask);
        if (!blank) continue;
        // SetSystemCursor takes ownership and destroys the handle on success.
        if (SetSystemCursor(blank, id)) {
            anyReplaced = true;
        } else {
            DestroyCursor(blank);
        }
    }
    return anyReplaced;
}

void restoreSystemCursors() {
    SystemParametersInfoW(SPI_SETCURSORS, 0, nullptr, 0);
}

struct CurtainContext {
    std::vector<HWND> windows;
    HWND watcherWindow = nullptr;
    bool active = false;
    bool cursorHidden = false;
    bool pendingLockExit = false;
    bool pendingLockIsDisconnect = false;
    ULONGLONG pendingLockStartMs = 0;
    std::vector<ULONGLONG> recentEscapes;
    std::atomic_bool* enabledFlag = nullptr;
    std::atomic<uint64_t>* lastLocalExitTickMs = nullptr;
    std::function<void()> onLocalExit;
    HWND hotkeyOwner = nullptr;
    HHOOK keyboardHook = nullptr;

    void cancelPendingLockExit() {
        pendingLockExit = false;
        pendingLockIsDisconnect = false;
        pendingLockStartMs = 0;
        if (hotkeyOwner && IsWindow(hotkeyOwner)) {
            KillTimer(hotkeyOwner, kTimerLockCheck);
        }
    }

    void destroyAll() {
        cancelPendingLockExit();
        if (cursorHidden) {
            restoreSystemCursors();
            cursorHidden = false;
        }
        gEscapeTargetHwnd.store(nullptr, std::memory_order_release);
        if (keyboardHook) {
            UnhookWindowsHookEx(keyboardHook);
            keyboardHook = nullptr;
        }
        if (hotkeyOwner) {
            KillTimer(hotkeyOwner, kTimerKeepTopmost);
            UnregisterHotKey(hotkeyOwner, kHotkeyCtrlAltEsc);
            UnregisterHotKey(hotkeyOwner, kHotkeyCtrlAltShiftP);
            WTSUnRegisterSessionNotification(hotkeyOwner);
            hotkeyOwner = nullptr;
        }
        for (HWND hwnd : windows) {
            if (IsWindow(hwnd)) {
                DestroyWindow(hwnd);
            }
        }
        windows.clear();
        if (watcherWindow) {
            if (IsWindow(watcherWindow)) {
                DestroyWindow(watcherWindow);
            }
            watcherWindow = nullptr;
        }
        recentEscapes.clear();
        active = false;
        if (enabledFlag) enabledFlag->store(false, std::memory_order_release);
    }

    void completeAuthenticatedExit() {
        if (!pendingLockExit || !active) return;
        const bool isDisconnect = pendingLockIsDisconnect;
        const auto cb = onLocalExit;
        if (!isDisconnect && lastLocalExitTickMs) {
            lastLocalExitTickMs->store(GetTickCount64(), std::memory_order_release);
        }
        destroyAll();
        if (!isDisconnect && cb) cb();
    }

    void requestAuthenticatedExit() {
        if (!active || pendingLockExit) return;
        pendingLockExit = true;
        pendingLockIsDisconnect = false;
        pendingLockStartMs = GetTickCount64();
        const bool lockTriggered = triggerWindowsLockScreen();
        if (!lockTriggered && !isCurrentProcessSessionLocked()) {
            // Fail-closed: if we could not engage Windows Lock Screen, keep curtains active.
            cancelPendingLockExit();
            return;
        }
        if (isCurrentProcessSessionLocked()) {
            completeAuthenticatedExit();
            return;
        }
        if (hotkeyOwner && IsWindow(hotkeyOwner)) {
            SetTimer(hotkeyOwner, kTimerLockCheck, 100, nullptr);
        }
    }

    void requestDisconnectLockAndDisable() {
        if (!active) {
            if (!isCurrentProcessSessionLocked()) {
                triggerWindowsLockScreen();
            }
            return;
        }
        pendingLockIsDisconnect = true;
        if (pendingLockExit) return;
        pendingLockExit = true;
        pendingLockStartMs = GetTickCount64();
        const bool lockTriggered = triggerWindowsLockScreen();
        if (!lockTriggered && !isCurrentProcessSessionLocked()) {
            // Remote disconnect: lock unavailable; still release curtains so host isn't permanently black.
            destroyAll();
            return;
        }
        if (isCurrentProcessSessionLocked()) {
            completeAuthenticatedExit();
            return;
        }
        if (hotkeyOwner && IsWindow(hotkeyOwner)) {
            SetTimer(hotkeyOwner, kTimerLockCheck, 100, nullptr);
        } else {
            destroyAll();
        }
    }
};

BOOL CALLBACK collectPhysicalMonitorRect(HMONITOR hmon, HDC, LPRECT rect, LPARAM user) {
    auto* rects = reinterpret_cast<std::vector<RECT>*>(user);
    if (!rect || rect->right <= rect->left || rect->bottom <= rect->top) {
        return TRUE;
    }
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    if (GetMonitorInfoW(hmon, &mi) && vdd::isVirtualOutput(mi.szDevice)) {
        // Never cover virtual displays; only physical displays get blacked out.
        return TRUE;
    }
    rects->push_back(*rect);
    return TRUE;
}

bool createCurtains(CurtainContext& ctx, std::string* errOut) {
    ctx.destroyAll();
    std::vector<RECT> monitors;
    EnumDisplayMonitors(nullptr, nullptr, collectPhysicalMonitorRect, reinterpret_cast<LPARAM>(&monitors));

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
        InvalidateRect(hwnd, nullptr, TRUE);
        ctx.windows.push_back(hwnd);
    }

    HWND owner = ctx.windows.empty() ? nullptr : ctx.windows.front();
    if (!owner) {
        // Headless / virtual-display-only host: keep a hidden top-level watcher window so
        // WM_DISPLAYCHANGE immediately covers any physical monitor plugged in later.
        owner = CreateWindowExW(
            WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
            kCurtainClass,
            L"",
            WS_POPUP,
            0, 0, 0, 0,
            nullptr, nullptr, hinst, &ctx
        );
        ctx.watcherWindow = owner;
    }

    if (owner) {
        RegisterHotKey(owner, kHotkeyCtrlAltEsc, MOD_CONTROL | MOD_ALT, VK_ESCAPE);
        RegisterHotKey(owner, kHotkeyCtrlAltShiftP, MOD_CONTROL | MOD_ALT | MOD_SHIFT, 'P');
        WTSRegisterSessionNotification(owner, NOTIFY_FOR_THIS_SESSION);
        ctx.hotkeyOwner = owner;
        if (!ctx.windows.empty()) {
            ctx.cursorHidden = hideSystemCursors();
            gEscapeTargetHwnd.store(owner, std::memory_order_release);
            ctx.keyboardHook = SetWindowsHookExW(WH_KEYBOARD_LL, passiveEscapeHook, hinst, 0);
            SetTimer(owner, kTimerKeepTopmost, 400, nullptr);
        }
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
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC hdc = BeginPaint(hwnd, &ps);
        RECT rc{};
        GetClientRect(hwnd, &rc);
        FillRect(hdc, &rc, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
        if (rc.right - rc.left >= 240 && rc.bottom - rc.top >= 120) {
            SetBkMode(hdc, TRANSPARENT);
            SetTextColor(hdc, RGB(78, 78, 84));
            HGDIOBJ oldFont = SelectObject(hdc, GetStockObject(DEFAULT_GUI_FONT));
            RECT textRc = rc;
            textRc.top = rc.bottom - 56;
            textRc.bottom = rc.bottom - 20;
            textRc.left += 24;
            textRc.right -= 24;
            const wchar_t* hint = exitHintText();
            DrawTextW(hdc, hint, -1, &textRc, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
            if (oldFont) SelectObject(hdc, oldFont);
        }
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_HOTKEY:
        if (ctx && (wParam == kHotkeyCtrlAltEsc || wParam == kHotkeyCtrlAltShiftP)) {
            ctx->requestAuthenticatedExit();
        }
        return 0;
    case kMsgEscapeTap:
        if (ctx && ctx->active && !ctx->pendingLockExit) {
            const ULONGLONG now = GetTickCount64();
            ctx->recentEscapes.push_back(now);
            auto& taps = ctx->recentEscapes;
            taps.erase(
                std::remove_if(taps.begin(), taps.end(), [now](ULONGLONG ts) { return now - ts > kEscapeWindowMs; }),
                taps.end()
            );
            if (taps.size() >= 3) {
                taps.clear();
                ctx->requestAuthenticatedExit();
            }
        }
        return 0;
    case WM_WTSSESSION_CHANGE:
        if (ctx && ctx->pendingLockExit && wParam == WTS_SESSION_LOCK) {
            ctx->completeAuthenticatedExit();
        }
        return 0;
    case WM_TIMER:
        if (ctx && wParam == kTimerKeepTopmost && ctx->active) {
            for (HWND w : ctx->windows) {
                if (IsWindow(w)) {
                    SetWindowPos(w, HWND_TOPMOST, 0, 0, 0, 0,
                                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
                }
            }
            return 0;
        }
        if (ctx && wParam == kTimerLockCheck && ctx->pendingLockExit) {
            if (isCurrentProcessSessionLocked()) {
                ctx->completeAuthenticatedExit();
            } else if (GetTickCount64() - ctx->pendingLockStartMs >= kLockConfirmTimeoutMs) {
                if (ctx->pendingLockIsDisconnect) {
                    ctx->destroyAll();
                } else {
                    // Fail-closed for local exit: lock did not complete in time; keep curtains active.
                    ctx->cancelPendingLockExit();
                }
            }
        }
        return 0;
    case WM_DISPLAYCHANGE:
        if (ctx && ctx->active && hwnd == ctx->hotkeyOwner) {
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

void PrivacyScreen::setOnLocalExit(std::function<void()> callback) {
    std::lock_guard lock(mu_);
    onLocalExit_ = std::move(callback);
}

bool PrivacyScreen::withinLocalExitGrace(uint64_t graceMs) const {
    const uint64_t last = lastLocalExitTickMs_.load(std::memory_order_acquire);
    if (last == 0) return false;
    const uint64_t now = GetTickCount64();
    return now >= last && (now - last) < graceMs;
}

void PrivacyScreen::clearLocalExitGrace() {
    lastLocalExitTickMs_.store(0, std::memory_order_release);
}

void PrivacyScreen::refreshMonitors() {
    std::lock_guard lock(mu_);
    if (!stopping_ && threadReady_ && threadId_ != 0 && enabled_.load(std::memory_order_acquire)) {
        PostThreadMessageW(threadId_, kMsgRefresh, 0, 0);
    }
}

void PrivacyScreen::lockAndDisableOnDisconnect() {
    std::unique_lock lock(mu_);
    if (stopping_) return;
    if (!thread_.joinable()) {
        lock.unlock();
        if (!isCurrentProcessSessionLocked()) {
            triggerWindowsLockScreen();
        }
        return;
    }
    if (threadReady_ && threadId_ != 0) {
        PostThreadMessageW(threadId_, kMsgLockAndDisable, 0, 0);
    }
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
    ctx.lastLocalExitTickMs = &lastLocalExitTickMs_;
    // Crash-recovery safeguard: ensure system cursors are restored if a prior host exited abruptly.
    restoreSystemCursors();

    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (msg.hwnd == nullptr && msg.message == kMsgApply) {
            bool target = false;
            uint64_t seq = 0;
            {
                std::lock_guard lock(mu_);
                target = desiredEnabled_;
                seq = pendingSeq_;
                ctx.onLocalExit = onLocalExit_;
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
        if (msg.hwnd == nullptr && msg.message == kMsgRefresh) {
            if (ctx.active) {
                std::string ignored;
                createCurtains(ctx, &ignored);
            }
            continue;
        }
        if (msg.hwnd == nullptr && msg.message == kMsgLockAndDisable) {
            ctx.requestDisconnectLockAndDisable();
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
