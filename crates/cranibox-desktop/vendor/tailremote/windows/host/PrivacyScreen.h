#pragma once
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

namespace tv {

/// Full-screen black privacy curtain covering every *physical* Windows monitor while a
/// remote viewer operates the host. Virtual displays (`MttVDD`) are excluded so both
/// physical and virtual displays remain usable remotely. Uses `WDA_EXCLUDEFROMCAPTURE`
/// so DXGI / WGC capture ignores the curtain and `WS_EX_TRANSPARENT | WS_EX_NOACTIVATE`
/// so local & remote input are never blocked.
///
/// Local exit requires Windows authentication: pressing `Ctrl+Alt+Esc`, `Ctrl+Alt+Shift+P`,
/// or `Esc ×3` invokes `LockWorkStation()` (impersonating the active console user when
/// running as a service) and only removes the black curtains once Windows confirms the
/// session is locked (fail-closed).
class PrivacyScreen {
public:
    PrivacyScreen() = default;
    ~PrivacyScreen();

    PrivacyScreen(const PrivacyScreen&) = delete;
    PrivacyScreen& operator=(const PrivacyScreen&) = delete;

    bool isSupported() const;
    bool isEnabled() const { return enabled_.load(std::memory_order_acquire); }
    bool setEnabled(bool enabled, std::string* errOut = nullptr);
    void lockAndDisableOnDisconnect();
    void refreshMonitors();
    void setOnLocalExit(std::function<void()> callback);
    bool withinLocalExitGrace(uint64_t graceMs = 60000) const;
    void clearLocalExitGrace();
    void shutdown();

private:
    void ensureThreadLocked(std::unique_lock<std::mutex>& lock);
    void threadMain();

    mutable std::mutex mu_;
    std::condition_variable cv_;
    std::thread thread_;
    unsigned long threadId_ = 0;
    bool threadReady_ = false;
    bool stopping_ = false;
    std::atomic_bool enabled_{false};
    std::atomic<uint64_t> lastLocalExitTickMs_{0};
    std::function<void()> onLocalExit_;

    // Pending command synchronized with the UI thread.
    uint64_t pendingSeq_ = 0;
    uint64_t completedSeq_ = 0;
    bool desiredEnabled_ = false;
    bool lastOk_ = true;
    std::string lastError_;
};

} // namespace tv
