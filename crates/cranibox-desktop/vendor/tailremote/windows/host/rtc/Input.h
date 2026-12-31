#pragma once
#include "../../../shared/input_state.h"
#include "input/Stylus.h"
#include <windows.h>
#include <cstdint>
#include <mutex>
#include <string_view>

namespace tv {
class Input {
public:
    using InputSink = void (*)(void* ctx, UINT count, const INPUT* events);
    using PenSink = Stylus::PenSink;

    explicit Input(RECT bounds, InputSink sink = nullptr, void* sinkCtx = nullptr,
                   PenSink penSink = nullptr, void* penSinkCtx = nullptr)
        : bounds_(bounds), sink_(sink), sinkCtx_(sinkCtx), stylus_(penSink, penSinkCtx) {
        tr_input_state_init(&state_, 0x1Du);
    }
    RECT bounds() { std::lock_guard lock(mutex_); return bounds_; }
    void setBounds(RECT bounds);
    void setStylusTimeoutMs(DWORD timeoutMs) {
        std::lock_guard lock(mutex_);
        stylus_.setInactivityTimeoutMs(timeoutMs);
    }
    void receiveBinary(const uint8_t* data, size_t len);
    void release();
    void close();
private:
    static void onStateKey(void* ctx, uint8_t key, bool down);
    static void onStateMouseButton(void* ctx, uint8_t button, bool down);
    static const tr_input_state_ops_t kStateOps;

    void sendInputs(UINT count, INPUT* events);
    void mouse(DWORD flags, LONG x = 0, LONG y = 0, DWORD data = 0);
    void sendKey(uint8_t encoded, bool up);
    void handleKey(std::string_view code, bool down);
    void handleWheel(double dxRaw, double dyRaw);
    void handleMagnify(uint8_t phase, bool hasPos, double x, double y, double amount);
    void releaseLocked();

    RECT bounds_;
    InputSink sink_ = nullptr;
    void* sinkCtx_ = nullptr;
    std::mutex mutex_;
    tr_input_state_t state_{};
    bool closed_ = false;
    double wheelX_ = 0.0;
    double wheelY_ = 0.0;
    double magnifyAccum_ = 0.0;
    Stylus stylus_;
};
}
