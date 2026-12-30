#pragma once
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>

namespace tv {

/// Full-screen black privacy curtain covering every Windows monitor while a remote
/// viewer operates the host. Uses `WDA_EXCLUDEFROMCAPTURE` so DXGI / WGC capture
/// ignores the curtain and `WS_EX_TRANSPARENT | WS_EX_NOACTIVATE` so injected
/// remote input passes straight through.
class PrivacyScreen {
public:
    PrivacyScreen() = default;
    ~PrivacyScreen();

    PrivacyScreen(const PrivacyScreen&) = delete;
    PrivacyScreen& operator=(const PrivacyScreen&) = delete;

    bool isSupported() const;
    bool isEnabled() const { return enabled_.load(std::memory_order_acquire); }
    bool setEnabled(bool enabled, std::string* errOut = nullptr);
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

    // Pending command synchronized with the UI thread.
    uint64_t pendingSeq_ = 0;
    uint64_t completedSeq_ = 0;
    bool desiredEnabled_ = false;
    bool lastOk_ = true;
    std::string lastError_;
};

} // namespace tv
