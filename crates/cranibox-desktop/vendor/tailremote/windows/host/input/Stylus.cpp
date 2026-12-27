#include "input/Stylus.h"
#include "media/DesktopSync.h"
#include <algorithm>
#include <chrono>
#include <cmath>

namespace tv {
namespace {

using CreateSyntheticPointerDeviceFn = HANDLE(WINAPI*)(POINTER_INPUT_TYPE, ULONG, ULONG);
using InjectSyntheticPointerInputFn = BOOL(WINAPI*)(HANDLE, const POINTER_TYPE_INFO*, UINT32);
using DestroySyntheticPointerDeviceFn = void(WINAPI*)(HANDLE);

constexpr ULONG kPointerFeedbackDefault = 1u;
constexpr UINT32 kSyntheticPenPointerId = 1u;

struct SyntheticPointerApi {
    CreateSyntheticPointerDeviceFn create = nullptr;
    InjectSyntheticPointerInputFn inject = nullptr;
    DestroySyntheticPointerDeviceFn destroy = nullptr;
    bool available = false;
};

INIT_ONCE g_apiOnce = INIT_ONCE_STATIC_INIT;
SyntheticPointerApi g_api{};

BOOL CALLBACK initSyntheticPointerApi(PINIT_ONCE, PVOID, PVOID*) {
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    if (!user32) user32 = LoadLibraryW(L"user32.dll");
    if (user32) {
        g_api.create = reinterpret_cast<CreateSyntheticPointerDeviceFn>(
            GetProcAddress(user32, "CreateSyntheticPointerDevice"));
        g_api.inject = reinterpret_cast<InjectSyntheticPointerInputFn>(
            GetProcAddress(user32, "InjectSyntheticPointerInput"));
        g_api.destroy = reinterpret_cast<DestroySyntheticPointerDeviceFn>(
            GetProcAddress(user32, "DestroySyntheticPointerDevice"));
        g_api.available = (g_api.create != nullptr && g_api.inject != nullptr && g_api.destroy != nullptr);
    }
    return TRUE;
}

const SyntheticPointerApi& api() {
    InitOnceExecuteOnce(&g_apiOnce, initSyntheticPointerApi, nullptr, nullptr);
    return g_api;
}

uint64_t steadyNowNs() {
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(now).count());
}

std::wstring currentThreadDesktopName() {
    return desktopObjectName(GetThreadDesktop(GetCurrentThreadId()));
}

uint16_t readLE16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) | static_cast<uint16_t>(static_cast<uint16_t>(p[1]) << 8);
}

uint32_t readLE32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0])
        | (static_cast<uint32_t>(p[1]) << 8)
        | (static_cast<uint32_t>(p[2]) << 16)
        | (static_cast<uint32_t>(p[3]) << 24);
}

LONG mapAxisToBounds(uint16_t raw, LONG lo, LONG hi) {
    const LONG span = std::max<LONG>(0, hi - lo - 1);
    const double norm = static_cast<double>(raw) / 65535.0;
    return lo + static_cast<LONG>(std::lround(norm * static_cast<double>(span)));
}

INT32 clampTiltDegrees(int16_t hundredths) {
    const int clamped = std::clamp<int>(hundredths, -9000, 9000);
    return static_cast<INT32>(clamped >= 0 ? (clamped + 50) / 100 : (clamped - 50) / 100);
}

UINT32 mapPressure1024(uint16_t raw) {
    return std::min<UINT32>(1024u, (static_cast<UINT32>(raw) * 1024u + 32767u) / 65535u);
}

UINT32 mapRotationDegrees(uint16_t hundredths) {
    const uint32_t clamped = std::min<uint32_t>(hundredths, 35999u);
    return ((clamped + 50u) / 100u) % 360u;
}

POINTER_TYPE_INFO makePenInfo(POINT pt, POINTER_FLAGS pointerFlags, PEN_FLAGS penFlags,
                              PEN_MASK penMask, UINT32 pressure, INT32 tiltX, INT32 tiltY,
                              UINT32 rotation) {
    POINTER_TYPE_INFO ti{};
    ti.type = PT_PEN;
    ti.penInfo.pointerInfo.pointerType = PT_PEN;
    ti.penInfo.pointerInfo.pointerId = kSyntheticPenPointerId;
    ti.penInfo.pointerInfo.ptPixelLocation = pt;
    ti.penInfo.pointerInfo.pointerFlags = pointerFlags;
    ti.penInfo.penFlags = penFlags;
    ti.penInfo.penMask = penMask;
    ti.penInfo.pressure = pressure;
    ti.penInfo.tiltX = tiltX;
    ti.penInfo.tiltY = tiltY;
    ti.penInfo.rotation = rotation;
    return ti;
}

void scheduleTpTimer(PTP_TIMER timer, uint64_t delayNs) {
    const uint64_t ticks100ns = std::max<uint64_t>(1ULL, delayNs / 100ULL);
    ULARGE_INTEGER ul{};
    ul.QuadPart = static_cast<ULONGLONG>(-static_cast<LONGLONG>(ticks100ns));
    FILETIME due{};
    due.dwLowDateTime = ul.LowPart;
    due.dwHighDateTime = ul.HighPart;
    SetThreadpoolTimer(timer, &due, 0, 25);
}

} // namespace

bool stylusSupported() {
    return api().available;
}

bool decodePenFrame(const uint8_t* data, size_t len, PenFrame& out) {
    if (!data || len != 20 || data[0] != 0x09u) return false;
    const uint8_t flags = data[1];
    out.phase = static_cast<uint8_t>(flags & 0x03u);
    out.barrel = (flags & 0x04u) != 0;
    out.eraser = (flags & 0x08u) != 0;
    out.hasHoverTilt = (flags & 0x10u) != 0;
    out.hasRoll = (flags & 0x20u) != 0;
    out.x = readLE16(data + 2);
    out.y = readLE16(data + 4);
    out.pressure = readLE16(data + 6);
    out.tiltX = static_cast<int16_t>(readLE16(data + 8));
    out.tiltY = static_cast<int16_t>(readLE16(data + 10));
    out.azimuth = readLE16(data + 12);
    out.roll = readLE16(data + 14);
    out.seq = readLE32(data + 16);
    return true;
}

Stylus::~Stylus() {
    PTP_TIMER timerToClose = nullptr;
    {
        std::lock_guard lock(mu_);
        closing_ = true;
        timerArmed_ = false;
        timerToClose = timer_;
        timer_ = nullptr;
    }
    if (timerToClose) {
        SetThreadpoolTimer(timerToClose, nullptr, 0, 0);
        WaitForThreadpoolTimerCallbacks(timerToClose, TRUE);
        CloseThreadpoolTimer(timerToClose);
    }
    std::lock_guard lock(mu_);
    releaseLocked();
}

void Stylus::setInactivityTimeoutMs(DWORD timeoutMs) {
    std::lock_guard lock(mu_);
    inactivityTimeoutNs_ = static_cast<uint64_t>(timeoutMs) * 1000000ULL;
    if (inactivityTimeoutNs_ == 0) {
        disarmTimerLocked();
    }
}

HANDLE Stylus::createDeviceLocked() {
    const auto& fn = api();
    if (!fn.available) return nullptr;
    HANDLE h = fn.create(PT_PEN, 1, kPointerFeedbackDefault);
    if (!h) {
        syncThreadInputDesktop();
        h = fn.create(PT_PEN, 1, kPointerFeedbackDefault);
    }
    if (h) {
        deviceDeskHandle_ = GetThreadDesktop(GetCurrentThreadId());
        deviceDesktop_ = desktopObjectName(deviceDeskHandle_);
    }
    return h;
}

void Stylus::destroyDeviceLocked() {
    if (device_) {
        api().destroy(device_);
        deviceDeskHandle_ = nullptr;
        device_ = nullptr;
        deviceDesktop_.clear();
    }
}

void Stylus::notifyDesktopChanged() {
    std::lock_guard lock(mu_);
    disarmTimerLocked();
    destroyDeviceLocked();
    inContact_ = false;
    inRange_ = false;
}

bool Stylus::emitLocked(const POINTER_TYPE_INFO& info, bool allowRecovery) {
    const POINTER_FLAGS pf = info.penInfo.pointerInfo.pointerFlags;
    const auto record = [&] {
        inRange_ = (pf & POINTER_FLAG_INRANGE) != 0;
        inContact_ = (pf & POINTER_FLAG_INCONTACT) != 0;
        return true;
    };
    if (sink_) {
        sink_(sinkCtx_, info);
        return record();
    }
    if (device_ && GetThreadDesktop(GetCurrentThreadId()) != deviceDeskHandle_ && !deviceDesktop_.empty()) {
        const auto curDesk = currentThreadDesktopName();
        if (!curDesk.empty() && _wcsicmp(curDesk.c_str(), deviceDesktop_.c_str()) != 0) {
            destroyDeviceLocked();
            inContact_ = false;
            inRange_ = false;
        }
    }
    const auto injectFirst = [&](bool retry) -> bool {
        if (pf == POINTER_FLAG_NONE || (pf & POINTER_FLAG_UP) != 0) return true;
        if ((pf & POINTER_FLAG_INCONTACT) && !(pf & POINTER_FLAG_DOWN)) {
            POINTER_TYPE_INFO initial = info;
            initial.penInfo.pointerInfo.pointerFlags =
                POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT | POINTER_FLAG_DOWN;
            if (api().inject(device_, &initial, 1)) return record();
            if (retry) return false;
        }
        return api().inject(device_, &info, 1) && record();
    };
    if (!device_) {
        if (!allowRecovery) return false;
        device_ = createDeviceLocked();
        if (!device_) return false;
        if (injectFirst(false)) return true;
    } else if (api().inject(device_, &info, 1)) {
        return record();
    }
    if (!allowRecovery) return false;

    const DWORD err = GetLastError();
    if (!syncThreadInputDesktop() && err != ERROR_INVALID_HANDLE &&
        err != ERROR_ACCESS_DENIED && err != ERROR_INVALID_PARAMETER) return false;
    destroyDeviceLocked();
    inContact_ = false;
    inRange_ = false;
    device_ = createDeviceLocked();
    return device_ && injectFirst(true);
}

void Stylus::armTimerLocked() {
    if (closing_ || !inRange_ || inContact_ || inactivityTimeoutNs_ == 0) return;
    if (!timer_) {
        timer_ = CreateThreadpoolTimer(&Stylus::onTimerCallback, this, nullptr);
        if (!timer_) return;
    }
    if (!timerArmed_) {
        scheduleTpTimer(timer_, inactivityTimeoutNs_);
        timerArmed_ = true;
    }
}

void Stylus::disarmTimerLocked() {
    if (timer_ && timerArmed_) {
        SetThreadpoolTimer(timer_, nullptr, 0, 0);
    }
    timerArmed_ = false;
}

VOID CALLBACK Stylus::onTimerCallback(PTP_CALLBACK_INSTANCE, PVOID context, PTP_TIMER) {
    auto* self = static_cast<Stylus*>(context);
    std::lock_guard lock(self->mu_);
    self->timerArmed_ = false;
    if (self->closing_ || !self->inRange_ || self->inContact_ || self->inactivityTimeoutNs_ == 0) {
        return;
    }
    const uint64_t nowNs = steadyNowNs();
    const uint64_t elapsedNs = nowNs >= self->lastActivityNs_ ? (nowNs - self->lastActivityNs_) : 0;
    if (elapsedNs < self->inactivityTimeoutNs_) {
        if (self->timer_) {
            scheduleTpTimer(self->timer_, self->inactivityTimeoutNs_ - elapsedNs);
            self->timerArmed_ = true;
        }
        return;
    }
    if (!self->sink_ && GetThreadDesktop(GetCurrentThreadId()) != self->deviceDeskHandle_) {
        const auto curDesk = currentThreadDesktopName();
        if (curDesk.empty() || _wcsicmp(curDesk.c_str(), self->deviceDesktop_.c_str()) != 0) {
            self->destroyDeviceLocked();
            self->inRange_ = false;
            self->inContact_ = false;
            return;
        }
    }
    self->leaveProximityLocked(false);
}

void Stylus::handle(const uint8_t* data, size_t len, const RECT& bounds) {
    PenFrame f{};
    if (!decodePenFrame(data, len, f)) return;

    std::lock_guard lock(mu_);
    if (closing_) return;

    if (f.phase == 0 || f.phase == 2) {
        if (f.seq != 0) {
            if (hasSeq_ && static_cast<int32_t>(f.seq - lastSeq_) <= 0) return;
            lastSeq_ = f.seq;
            hasSeq_ = true;
        }
    } else {
        if (f.seq != 0 && (!hasSeq_ || static_cast<int32_t>(f.seq - lastSeq_) > 0)) {
            lastSeq_ = f.seq;
            hasSeq_ = true;
        }
    }

    const POINT pt{
        mapAxisToBounds(f.x, bounds.left, bounds.right),
        mapAxisToBounds(f.y, bounds.top, bounds.bottom),
    };

    if (inRange_ && f.eraser != currentEraser_) {
        if (inContact_) {
            emitLocked(makePenInfo(
                lastPt_,
                POINTER_FLAG_INRANGE | POINTER_FLAG_UP,
                currentEraser_ ? PEN_FLAG_INVERTED : PEN_FLAG_NONE,
                PEN_MASK_PRESSURE,
                0, 0, 0, 0));
        }
        if (inRange_) {
            emitLocked(makePenInfo(lastPt_, POINTER_FLAG_NONE, PEN_FLAG_NONE, PEN_MASK_NONE, 0, 0, 0, 0));
        }
    }

    currentEraser_ = f.eraser;
    lastPt_ = pt;
    lastActivityNs_ = steadyNowNs();

    const PEN_MASK mask = PEN_MASK_PRESSURE | PEN_MASK_TILT_X | PEN_MASK_TILT_Y
        | (f.hasRoll ? PEN_MASK_ROTATION : 0);
    const INT32 clampedTx = clampTiltDegrees(f.tiltX);
    const INT32 clampedTy = clampTiltDegrees(f.tiltY);
    const UINT32 rot = f.hasRoll ? mapRotationDegrees(f.roll) : 0u;
    const PEN_FLAGS barrelFlag = f.barrel ? PEN_FLAG_BARREL : PEN_FLAG_NONE;
    const PEN_FLAGS hoverPenFlags = barrelFlag | (f.eraser ? PEN_FLAG_INVERTED : PEN_FLAG_NONE);
    const PEN_FLAGS contactPenFlags = barrelFlag
        | (f.eraser ? (PEN_FLAG_ERASER | PEN_FLAG_INVERTED) : PEN_FLAG_NONE);

    switch (f.phase) {
    case 0: {
        if (inContact_) {
            emitLocked(makePenInfo(pt, POINTER_FLAG_INRANGE | POINTER_FLAG_UP, hoverPenFlags, mask,
                                   0, clampedTx, clampedTy, rot));
        }
        const INT32 tx = f.hasHoverTilt ? clampedTx : 0;
        const INT32 ty = f.hasHoverTilt ? clampedTy : 0;
        emitLocked(makePenInfo(pt, POINTER_FLAG_INRANGE | POINTER_FLAG_UPDATE, hoverPenFlags, mask,
                               0, tx, ty, rot));
        armTimerLocked();
        break;
    }
    case 1: {
        disarmTimerLocked();
        const POINTER_FLAGS pFlags = inContact_
            ? (POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT | POINTER_FLAG_UPDATE)
            : (POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT | POINTER_FLAG_DOWN);
        emitLocked(makePenInfo(pt, pFlags, contactPenFlags, mask,
                               mapPressure1024(f.pressure), clampedTx, clampedTy, rot));
        break;
    }
    case 2: {
        if (inContact_) {
            emitLocked(makePenInfo(pt, POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT | POINTER_FLAG_UPDATE,
                                   contactPenFlags, mask, mapPressure1024(f.pressure),
                                   clampedTx, clampedTy, rot));
        } else {
            const INT32 tx = f.hasHoverTilt ? clampedTx : 0;
            const INT32 ty = f.hasHoverTilt ? clampedTy : 0;
            emitLocked(makePenInfo(pt, POINTER_FLAG_INRANGE | POINTER_FLAG_UPDATE, hoverPenFlags,
                                   mask, 0, tx, ty, rot));
            armTimerLocked();
        }
        break;
    }
    case 3: {
        if (inContact_) {
            emitLocked(makePenInfo(pt, POINTER_FLAG_INRANGE | POINTER_FLAG_UP, hoverPenFlags, mask,
                                   0, clampedTx, clampedTy, rot));
        }
        armTimerLocked();
        break;
    }
    default:
        break;
    }
}

void Stylus::leaveProximityLocked(bool allowRecovery) {
    if (!inRange_ && !inContact_) return;
    disarmTimerLocked();
    if (inContact_) {
        emitLocked(makePenInfo(
            lastPt_,
            POINTER_FLAG_INRANGE | POINTER_FLAG_UP,
            currentEraser_ ? PEN_FLAG_INVERTED : PEN_FLAG_NONE,
            PEN_MASK_PRESSURE,
            0, 0, 0, 0), allowRecovery);
        inContact_ = false;
    }
    if (inRange_) {
        emitLocked(makePenInfo(lastPt_, POINTER_FLAG_NONE, PEN_FLAG_NONE, PEN_MASK_NONE, 0, 0, 0, 0), allowRecovery);
        inRange_ = false;
    }
}

bool Stylus::leaveHoverProximity() {
    std::lock_guard lock(mu_);
    if (inContact_) return false;
    if (inRange_) leaveProximityLocked();
    return true;
}

void Stylus::leaveProximity() {
    std::lock_guard lock(mu_);
    leaveProximityLocked();
}

void Stylus::releaseLocked() {
    leaveProximityLocked();
    destroyDeviceLocked();
    hasSeq_ = false;
    lastSeq_ = 0;
}

void Stylus::release() {
    std::lock_guard lock(mu_);
    releaseLocked();
}

} // namespace tv
