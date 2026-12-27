#pragma once
#include <windows.h>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>

namespace tv {

bool stylusSupported();

struct PenFrame {
    uint8_t phase = 0;
    bool barrel = false;
    bool eraser = false;
    bool hasHoverTilt = false;
    bool hasRoll = false;
    uint16_t x = 0;
    uint16_t y = 0;
    uint16_t pressure = 0;
    int16_t tiltX = 0;
    int16_t tiltY = 0;
    uint16_t azimuth = 0;
    uint16_t roll = 0;
    uint32_t seq = 0;
};

bool decodePenFrame(const uint8_t* data, size_t len, PenFrame& out);

class Stylus {
public:
    using PenSink = void (*)(void* ctx, const POINTER_TYPE_INFO& info);

    explicit Stylus(PenSink sink = nullptr, void* sinkCtx = nullptr, DWORD inactivityTimeoutMs = 1500)
        : sink_(sink),
          sinkCtx_(sinkCtx),
          inactivityTimeoutNs_(static_cast<uint64_t>(inactivityTimeoutMs) * 1000000ULL) {}
    ~Stylus();

    Stylus(const Stylus&) = delete;
    Stylus& operator=(const Stylus&) = delete;

    void setInactivityTimeoutMs(DWORD timeoutMs);

    void notifyDesktopChanged();
    void handle(const uint8_t* data, size_t len, const RECT& bounds);
    bool leaveHoverProximity();
    void leaveProximity();
    void release();

private:
    static VOID CALLBACK onTimerCallback(PTP_CALLBACK_INSTANCE instance, PVOID context, PTP_TIMER timer);

    HANDLE createDeviceLocked();
    bool emitLocked(const POINTER_TYPE_INFO& info, bool allowRecovery = true);
    void destroyDeviceLocked();
    void leaveProximityLocked(bool allowRecovery = true);
    void releaseLocked();
    void armTimerLocked();
    void disarmTimerLocked();

    std::mutex mu_;
    PenSink sink_ = nullptr;
    void* sinkCtx_ = nullptr;
    HDESK deviceDeskHandle_ = nullptr;
    HANDLE device_ = nullptr;
    std::wstring deviceDesktop_;
    PTP_TIMER timer_ = nullptr;
    uint64_t inactivityTimeoutNs_ = 1500ULL * 1000000ULL;
    uint64_t lastActivityNs_ = 0;
    bool timerArmed_ = false;
    bool closing_ = false;
    POINT lastPt_{};
    uint32_t lastSeq_ = 0;
    bool hasSeq_ = false;
    bool inRange_ = false;
    bool inContact_ = false;
    bool currentEraser_ = false;
};

} // namespace tv
