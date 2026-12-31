#pragma once
#include <windows.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <mutex>
#include <optional>
#include <vector>

// [CraniBox] Tracks physical host mouse movement on the streamed monitor (for extended
// virtual display usage) and emits 6-byte binary frames (opcode 0x20) when the human at
// the host physically moves the mouse onto the streamed screen.
class HostCursorTracker {
public:
    static constexpr uint8_t kWireOpcode = 0x20u;

    void noteRemotePointerInput(POINT pt) {
        std::lock_guard lock(mu_);
        lastRemoteMs_ = GetTickCount64();
        lastRemotePt_ = pt;
    }

    void reset() {
        std::lock_guard lock(mu_);
        hasObserved_ = false;
        hostActive_ = false;
        lastSentVisible_ = false;
        lastSentX_ = 0;
        lastSentY_ = 0;
    }

    std::optional<std::vector<uint8_t>> pollFrame(RECT bounds) {
        const LONG width = bounds.right - bounds.left;
        const LONG height = bounds.bottom - bounds.top;
        if (width <= 0 || height <= 0) return std::nullopt;

        POINT pt{};
        if (!GetCursorPos(&pt)) return std::nullopt;

        std::lock_guard lock(mu_);
        const uint64_t now = GetTickCount64();
        if (lastRemoteMs_ > lastRemoteSeenMs_) {
            lastRemoteSeenMs_ = lastRemoteMs_;
            lastObservedPt_ = pt;
            hasObserved_ = true;
            hostActive_ = false;
            return emitIfChangedLocked(false, 0, 0);
        }

        const bool recentRemote = (lastRemoteMs_ > 0) && (now >= lastRemoteMs_) && ((now - lastRemoteMs_) < 250ULL);
        if (hasObserved_) {
            const double dx = static_cast<double>(pt.x - lastObservedPt_.x);
            const double dy = static_cast<double>(pt.y - lastObservedPt_.y);
            if (std::hypot(dx, dy) >= 2.0) {
                const double rdx = static_cast<double>(pt.x - lastRemotePt_.x);
                const double rdy = static_cast<double>(pt.y - lastRemotePt_.y);
                const bool nearRemote = recentRemote && (std::hypot(rdx, rdy) <= 8.0);
                if (!nearRemote) hostActive_ = true;
            }
        }
        lastObservedPt_ = pt;
        hasObserved_ = true;

        const bool inside = pt.x >= bounds.left && pt.x < bounds.right &&
                            pt.y >= bounds.top && pt.y < bounds.bottom;
        if (!hostActive_ || !inside) {
            return emitIfChangedLocked(false, 0, 0);
        }

        const double nx = std::clamp(static_cast<double>(pt.x - bounds.left) / static_cast<double>(width), 0.0, 1.0);
        const double ny = std::clamp(static_cast<double>(pt.y - bounds.top) / static_cast<double>(height), 0.0, 1.0);
        const uint16_t xU16 = static_cast<uint16_t>(std::lround(nx * 65535.0));
        const uint16_t yU16 = static_cast<uint16_t>(std::lround(ny * 65535.0));
        return emitIfChangedLocked(true, xU16, yU16);
    }

private:
    std::optional<std::vector<uint8_t>> emitIfChangedLocked(bool visible, uint16_t x, uint16_t y) {
        if (visible == lastSentVisible_ && (!visible || (x == lastSentX_ && y == lastSentY_))) {
            return std::nullopt;
        }
        lastSentVisible_ = visible;
        lastSentX_ = x;
        lastSentY_ = y;
        return std::vector<uint8_t>{
            kWireOpcode,
            static_cast<uint8_t>(visible ? 1u : 0u),
            static_cast<uint8_t>(x & 0xFFu),
            static_cast<uint8_t>((x >> 8) & 0xFFu),
            static_cast<uint8_t>(y & 0xFFu),
            static_cast<uint8_t>((y >> 8) & 0xFFu),
        };
    }

    std::mutex mu_;
    uint64_t lastRemoteMs_ = 0;
    uint64_t lastRemoteSeenMs_ = 0;
    POINT lastRemotePt_{};
    POINT lastObservedPt_{};
    bool hasObserved_ = false;
    bool hostActive_ = false;
    bool lastSentVisible_ = false;
    uint16_t lastSentX_ = 0;
    uint16_t lastSentY_ = 0;
};
