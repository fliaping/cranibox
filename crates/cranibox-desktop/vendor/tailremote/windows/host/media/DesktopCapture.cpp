#include "Desktop.h"
#include "MediaClock.h"
#include "CapturePolicy.h"
#include "DesktopSync.h"
#include "GraphicsCapture.h"
#include "WgcTrayBridge.h"

namespace tv {
namespace {
const char* querySystemCursorShape() {
    struct Entry { HCURSOR handle; const char* css; };
    static const Entry kCursors[] = {
        {LoadCursorW(nullptr, IDC_IBEAM),       "text"},
        {LoadCursorW(nullptr, IDC_HAND),        "pointer"},
        {LoadCursorW(nullptr, IDC_SIZEWE),      "ew-resize"},
        {LoadCursorW(nullptr, IDC_SIZENS),      "ns-resize"},
        {LoadCursorW(nullptr, IDC_SIZENWSE),    "nwse-resize"},
        {LoadCursorW(nullptr, IDC_SIZENESW),    "nesw-resize"},
        {LoadCursorW(nullptr, IDC_SIZEALL),     "move"},
        {LoadCursorW(nullptr, IDC_WAIT),        "wait"},
        {LoadCursorW(nullptr, IDC_APPSTARTING), "progress"},
        {LoadCursorW(nullptr, IDC_CROSS),       "crosshair"},
        {LoadCursorW(nullptr, IDC_NO),          "not-allowed"},
        {LoadCursorW(nullptr, IDC_ARROW),       "default"},
    };
    static const bool kInteractiveSession = []() {
        DWORD sid = 0;
        return ProcessIdToSessionId(GetCurrentProcessId(), &sid) != FALSE && sid != 0;
    }();
    CURSORINFO ci{sizeof(ci)};
    if (!GetCursorInfo(&ci))
        return "default";
    if (isSystemCursorHidden(true, ci.flags, kInteractiveSession, GetSystemMetrics(SM_MOUSEPRESENT) != 0))
        return "none";
    if (!ci.hCursor)
        return "default";
    for (const auto& e : kCursors) {
        if (ci.hCursor == e.handle) return e.css;
    }
    return "default";
}
} // namespace

bool Desktop::isSecureDesktopActive() {
    HDESK input = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
    if (!input) return false;
    wchar_t name[128]{};
    DWORD needed = 0;
    bool got = GetUserObjectInformationW(input, UOI_NAME, name, sizeof(name), &needed) != FALSE;
    CloseDesktop(input);
    return got && _wcsicmp(name, L"Default") != 0;
}

const char* Desktop::captureMode() const {
    if (softwareGdiFallback_) return "gdi_software";
    if (wgcBridge_) return "wgc_bridge";
    if (graphics_) return "wgc";
    if (duplication_) return "dxgi";
    if (gdiSecureFallback_) return "gdi_secure";
    return "none";
}

bool Desktop::openDefaultCapture(bool showCursor) {
    // Try the user-session tray bridge before in-process WGC.
    if (openBridge(showCursor, true)) return true;
    graphics_ = GraphicsCapture::create(monitor_, device_.Get(), nullptr, showCursor, true, nullptr, nullptr, hdr_);
    if (graphics_) {
        firstWgcFrameBy_ = GetTickCount64() + 2000;
        return true;
    }
    return false;
}

bool Desktop::openBridge(bool showCursor, bool requireBorderless) {
    if (bridgeUnsupported_) return false;
    if (requireBorderless ? bridgeBorderlessUnsupported_ : !bridgeBorderlessUnsupported_) {
        return false;
    }
    if (!requireBorderless && GetTickCount64() < nextBridgeRetryAt_) {
        return false;
    }
    BridgeConnectStatus status = BridgeConnectStatus::Transient;
    wgcBridge_ = WgcBridgeClient::connect(device_.Get(), adapterLuid_, displayName_,
        bounds_.right - bounds_.left, bounds_.bottom - bounds_.top, showCursor, hdr_, &status,
        requireBorderless);
    const ULONGLONG afterConnect = GetTickCount64();
    if (status == BridgeConnectStatus::Unsupported) {
        bridgeUnsupported_ = true;
    } else if (status == BridgeConnectStatus::BorderlessUnsupported) {
        bridgeBorderlessUnsupported_ = true;
        nextBridgeRetryAt_ = 0;
    }
    if (wgcBridge_) {
        if (!requireBorderless) {
            firstBridgeFrameBy_ = afterConnect + kDesktopFallbackGraceMs;
            triedBorderedBridge_ = true;
        } else {
            firstBridgeFrameBy_ = 0;
        }
        return true;
    }
    if (!requireBorderless) {
        nextBridgeRetryAt_ = afterConnect + 2000;
    }
    return false;
}

void Desktop::resetCachedCaptureState() {
    duplication_.Reset();
    duplicationRotation_ = DXGI_MODE_ROTATION_IDENTITY;
    received_ = false;
    lastFrameSrv_.Reset();
    lastFrame_.Reset();
    capturedFrame_.Reset();
    capturedRotation_ = DXGI_MODE_ROTATION_IDENTITY;
    cachedSrcSrv_.Reset();
    cachedSrcTex_.Reset();
    cachedSrcFormat_ = DXGI_FORMAT_UNKNOWN;
    cursorEmbedded_ = false;
    lastShowCursor_ = false;
}

CaptureResult Desktop::captureFrame(unsigned timeout, bool showCursor, std::string* err) {
    cursorShape_ = querySystemCursorShape();
    if (softwareGdiFallback_) {
        return captureSoftwareGdi(timeout, showCursor, err);
    }
    bool secureActive = isSecureDesktopActive();
    if (monitorCapture_) {
        const ULONGLONG now = GetTickCount64();
        if (now >= nextHdrCheckAt_) {
            nextHdrCheckAt_ = now + 1000;
            const bool currentHdr = queryLiveOutputHdr(adapterLuid_, displayName_, outputDevice_.Get(), hdr_);
            if (currentHdr != hdr_) {
                return CaptureResult::Recreate;
            }
            if (hdr_) {
                sdrWhiteScale_ = querySdrWhiteScale(displayName_);
            }
        }
        if (!secureActive) {
            secureDupDeadline_ = 0;
            if ((usingFallbackAdapter_ || gdiSecureFallback_) && checkThreadInputDesktop().mismatch) {
                return CaptureResult::DesktopSwitch;
            }
            if (usingFallbackAdapter_) {
                return CaptureResult::Recreate;
            }
            if (gdiSecureFallback_) {
                gdiSecureFallback_ = false;
                nextGdiCaptureAt_ = 0;
                resetCachedCaptureState();
                nextBridgeRetryAt_ = 0;
                triedBorderedBridge_ = false;
                triedBorderedWgc_ = false;
                if (openDefaultCapture(showCursor)) {
                    return CaptureResult::Timeout;
                }
            }
        } else if (gdiSecureFallback_) {
            return captureSecureGdi(timeout, showCursor, err);
        }
    }
    bool sizeMismatch = false;
    bool convertFailed = false;
    auto convertFrame = [this, &sizeMismatch, &convertFailed, err](ID3D11Texture2D* texture, auto size) {
        captureTimeNs_ = graphics_->captureTimeNs();
        D3D11_TEXTURE2D_DESC desc{};
        texture->GetDesc(&desc);
        if ((monitorCapture_ && (size.Width != bounds_.right - bounds_.left || size.Height != bounds_.bottom - bounds_.top)) ||
            int(desc.Width) != (bounds_.right - bounds_.left) || int(desc.Height) != (bounds_.bottom - bounds_.top)) {
            sizeMismatch = true;
            return;
        }
        if (!convert(texture, err)) convertFailed = true;
    };
    if (wgcBridge_) {
        cursorEmbedded_ = false;
        if (!secureActive) {
            bool convErr = false;
            auto result = wgcBridge_->read(timeout, showCursor, [this, &convErr, err](auto* texture, uint64_t captureNs) {
                captureTimeNs_ = captureNs;
                if (!convert(texture, err)) { convErr = true; return false; }
                return true;
            });
            if (convErr) return CaptureResult::Error;
            if (result == BridgeResult::Frame) {
                firstBridgeFrameBy_ = 0;
                fallbackDupDeadline_ = 0;
                triedBorderedBridge_ = false;
                triedBorderedWgc_ = false;
                return CaptureResult::Frame;
            }
            if (result == BridgeResult::Timeout) {
                if (!firstBridgeFrameBy_ || GetTickCount64() < firstBridgeFrameBy_) {
                    return CaptureResult::Timeout;
                }
            }
            if (result == BridgeResult::Recreate) return CaptureResult::Recreate;
        }
        wgcBridge_.reset();
        firstBridgeFrameBy_ = 0;
        nextBridgeRetryAt_ = GetTickCount64() + 2000;
        received_ = false;
        lastFrameSrv_.Reset();
        lastFrame_.Reset();
    }
    if (graphics_) {
        cursorEmbedded_ = false;
        graphics_->setCursor(showCursor);
        bool readErr = false;
        if (graphics_->read(timeout, convertFrame, &readErr, err)) {
            if (convertFailed) return CaptureResult::Error;
            firstWgcFrameBy_ = 0;
            fallbackDupDeadline_ = 0;
            triedBorderedBridge_ = false;
            triedBorderedWgc_ = false;
            return sizeMismatch ? CaptureResult::Recreate : CaptureResult::Frame;
        }
        secureActive = isSecureDesktopActive();
        if (readErr) {
            if (!monitorCapture_) return CaptureResult::Error;
            if (device_->GetDeviceRemovedReason() != S_OK) return CaptureResult::Recreate;
        } else if (!monitorCapture_ || (!secureActive &&
            (!firstWgcFrameBy_ || GetTickCount64() < firstWgcFrameBy_))) {
            return CaptureResult::Timeout;
        }
        graphics_.reset();
        firstWgcFrameBy_ = 0;
        if (!secureActive && openBridge(showCursor, true)) return CaptureResult::Timeout;
    }
    if (monitorCapture_ && !bridgeUnsupported_ && !bridgeBorderlessUnsupported_ && !secureActive) {
        const ULONGLONG now = GetTickCount64();
        if (now >= nextBridgeRetryAt_) {
            nextBridgeRetryAt_ = now + 2000;
            if (openBridge(showCursor, true)) {
                duplication_.Reset();
                duplicationRotation_ = DXGI_MODE_ROTATION_IDENTITY;
                received_ = false;
                lastFrameSrv_.Reset();
                lastFrame_.Reset();
                cursorEmbedded_ = false;
                return CaptureResult::Timeout;
            }
        }
    }
    if (!duplication_) {
        if (device_->GetDeviceRemovedReason() != S_OK) return CaptureResult::Recreate;
        const auto sync = checkThreadInputDesktop();
        if (sync.mismatch) {
            return CaptureResult::DesktopSwitch;
        }
        const char* dupOp = "Duplicate desktop output";
        const HRESULT dupHr = duplicateOutput(&dupOp);
        if (FAILED(dupHr)) {
            const auto kind = classifyDuplicationError(dupHr);
            if (kind == DuplicationErrorKind::DeviceLost) {
                return CaptureResult::Recreate;
            }
            if (monitorCapture_) {
                if (isSecureDesktopActive()) {
                    if (!outputDevice_ && !usingFallbackAdapter_) {
                        ComPtr<IDXGIFactory1> factory;
                        ComPtr<IDXGIAdapter1> fallbackAdapter;
                        ComPtr<IDXGIOutput1> fallbackOutput;
                        const bool hasOther = SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) && factory &&
                            findOutputOnAnyHardwareAdapter(factory.Get(), displayName_.c_str(), adapterLuid_,
                                                           fallbackAdapter, fallbackOutput);
                        if (shouldRecreateForFallbackAdapter(true, false, hasOther, usingFallbackAdapter_)) {
                            return CaptureResult::Recreate;
                        }
                    }
                    const ULONGLONG now = GetTickCount64();
                    secureDupDeadline_ = startDeadlineOnce(secureDupDeadline_, now, kSecureDesktopGraceMs);
                    const bool graceExpired = now >= secureDupDeadline_;
                    if (kind == DuplicationErrorKind::Transient && !graceExpired) {
                        return CaptureResult::Timeout;
                    }
                    if (tryEnableSecureGdiFallback(
                            shouldActivateSecureGdiFallback(kind, graceExpired, sync.attachedToInput && sync.isSecure),
                            sync, dupHr, dupOp, err)) {
                        return captureSecureGdi(timeout, showCursor, err);
                    }
                    return CaptureResult::Error;
                }
                ULONGLONG now = GetTickCount64();
                fallbackDupDeadline_ = startDeadlineOnce(fallbackDupDeadline_, now, kDesktopFallbackGraceMs);
                const bool graceExpired = now >= fallbackDupDeadline_;
                const bool fallbackBeforeWgc = shouldFallbackBeforeWgcRetry(monitorCapture_, false, kind, graceExpired);
                if (bridgeBorderlessUnsupported_ && !triedBorderedBridge_) {
                    if (fallbackBeforeWgc) triedBorderedBridge_ = true;
                    if (openBridge(showCursor, false)) {
                        return CaptureResult::Timeout;
                    }
                    now = GetTickCount64();
                }
                if (bridgeBorderlessUnsupported_ ? !triedBorderedWgc_ : !fallbackBeforeWgc) {
                    if (bridgeBorderlessUnsupported_) triedBorderedWgc_ = true;
                    graphics_ = GraphicsCapture::create(monitor_, device_.Get(), nullptr, showCursor, false, nullptr, nullptr, hdr_);
                    if (graphics_) {
                        triedBorderedWgc_ = true;
                        firstWgcFrameBy_ = now + 2000;
                        return CaptureResult::Timeout;
                    }
                }
                if (fallbackBeforeWgc || shouldFallbackToSoftwareGdiOnDupError(monitorCapture_, false, kind, graceExpired)) {
                    if (initSoftwareGdiFallback(err, true)) {
                        return captureSoftwareGdi(timeout, showCursor, err);
                    }
                    return CaptureResult::Error;
                }
                if (kind != DuplicationErrorKind::Transient) {
                    setHrError(dupHr, dupOp, err);
                    return CaptureResult::Error;
                }
            }
            return CaptureResult::Timeout;
        }
        if (monitorCapture_ && isSecureDesktopActive() && !received_) {
            secureDupDeadline_ = startDeadlineOnce(secureDupDeadline_, GetTickCount64(), kSecureDesktopGraceMs);
        }
    }
    DXGI_OUTDUPL_FRAME_INFO info{};
    ComPtr<IDXGIResource> resource;
    auto hr = duplication_->AcquireNextFrame(timeout, &info, &resource);
    if (hr == DXGI_ERROR_WAIT_TIMEOUT && (received_ || isSecureDesktopActive())) {
        if (!received_ && monitorCapture_ && isSecureDesktopActive()) {
            const ULONGLONG now = GetTickCount64();
            secureDupDeadline_ = startDeadlineOnce(secureDupDeadline_, now, kSecureDesktopGraceMs);
            if (now >= secureDupDeadline_) {
                const auto sync = checkThreadInputDesktop();
                if (sync.mismatch) {
                    return CaptureResult::DesktopSwitch;
                }
                if (tryEnableSecureGdiFallback(
                        shouldFallbackFromSecureTimeout(received_, true, sync.attachedToInput && sync.isSecure),
                        sync, DXGI_ERROR_WAIT_TIMEOUT, "Acquire first secure desktop frame", err)) {
                    return captureSecureGdi(timeout, showCursor, err);
                }
                return CaptureResult::Error;
            }
            return CaptureResult::Timeout;
        }
        if (showCursor != lastShowCursor_ && lastFrame_) {
            lastShowCursor_ = showCursor;
            captureTimeNs_ = mediaNowNs();
            DXGI_MODE_ROTATION frameRotation = duplicationRotation_;
            ID3D11Texture2D* frame = showCursor ? compositeCursor(lastFrame_.Get(), frameRotation) : lastFrame_.Get();
            if (!convert(frame, err, frameRotation))
                return CaptureResult::Error;
            return CaptureResult::Frame;
        }
        return CaptureResult::Timeout;
    }
    if (hr == DXGI_ERROR_ACCESS_LOST) {
        resetCachedCaptureState();
        if (checkThreadInputDesktop().mismatch) {
            return CaptureResult::DesktopSwitch;
        }
        // Switch back to WGC when returning from Winlogon to the Default desktop.
        if (monitorCapture_ && !isSecureDesktopActive()) {
            secureDupDeadline_ = 0;
            if (usingFallbackAdapter_) return CaptureResult::Recreate;
            if (openDefaultCapture(showCursor)) return CaptureResult::Timeout;
        }
        const bool dupOk = SUCCEEDED(duplicateOutput());
        if (const bool secure = isSecureDesktopActive(); dupOk || secure) {
            if (secure && monitorCapture_) {
                secureDupDeadline_ = startDeadlineOnce(secureDupDeadline_, GetTickCount64(), kSecureDesktopGraceMs);
            }
            return CaptureResult::Timeout;
        }
    }
    if (hr == DXGI_ERROR_WAIT_TIMEOUT || hr == DXGI_ERROR_ACCESS_LOST) {
        ULONGLONG now = GetTickCount64();
        if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
            fallbackDupDeadline_ = startDeadlineOnce(fallbackDupDeadline_, now, kDesktopFallbackGraceMs);
            const bool graceExpired = now >= fallbackDupDeadline_;
            if (bridgeBorderlessUnsupported_) {
                if (!shouldFallbackToSoftwareGdiOnFirstFrameTimeout(monitorCapture_, false, received_, graceExpired)) {
                    return CaptureResult::Timeout;
                }
                if (!triedBorderedBridge_) {
                    if (openBridge(showCursor, false)) {
                        duplication_.Reset();
                        return CaptureResult::Timeout;
                    }
                    now = GetTickCount64();
                }
                if (triedBorderedWgc_) {
                    if (initSoftwareGdiFallback(err, true)) {
                        return captureSoftwareGdi(timeout, showCursor, err);
                    }
                    return CaptureResult::Error;
                }
                triedBorderedWgc_ = true;
            } else if (shouldFallbackToSoftwareGdiOnFirstFrameTimeout(monitorCapture_, false, received_, graceExpired)) {
                if (initSoftwareGdiFallback(err, true)) {
                    return captureSoftwareGdi(timeout, showCursor, err);
                }
                return CaptureResult::Error;
            }
        } else if (bridgeBorderlessUnsupported_) {
            if (monitorCapture_ && !isSecureDesktopActive() && !triedBorderedBridge_) {
                if (openBridge(showCursor, false)) {
                    duplication_.Reset();
                    return CaptureResult::Timeout;
                }
                now = GetTickCount64();
            }
            if (triedBorderedWgc_) {
                duplication_.Reset();
                duplicateOutput();
                return CaptureResult::Timeout;
            }
            triedBorderedWgc_ = true;
        }
        graphics_ = GraphicsCapture::create(monitor_, device_.Get(), nullptr, showCursor, false, nullptr, nullptr, hdr_);
        if (!graphics_) {
            if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
                if (bridgeBorderlessUnsupported_ &&
                    shouldFallbackToSoftwareGdiOnFirstFrameTimeout(monitorCapture_, false, received_, now >= fallbackDupDeadline_)) {
                    if (initSoftwareGdiFallback(err, true)) {
                        return captureSoftwareGdi(timeout, showCursor, err);
                    }
                    return CaptureResult::Error;
                }
                return CaptureResult::Timeout;
            }
            duplication_.Reset();
            duplicateOutput();
            return CaptureResult::Timeout;
        }
        duplication_.Reset();
        triedBorderedWgc_ = true;
        firstWgcFrameBy_ = now + 2000;
        bool readErr = false;
        if (graphics_->read(timeout, convertFrame, &readErr, err)) {
            if (convertFailed) return CaptureResult::Error;
            firstWgcFrameBy_ = 0;
            fallbackDupDeadline_ = 0;
            triedBorderedBridge_ = false;
            triedBorderedWgc_ = false;
            return sizeMismatch ? CaptureResult::Recreate : CaptureResult::Frame;
        }
        return readErr ? CaptureResult::Error : CaptureResult::Timeout;
    }
    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
        return CaptureResult::Recreate;
    }
    if (!setHrError(hr, "Acquire desktop frame", err)) return CaptureResult::Error;
    struct Release { IDXGIOutputDuplication* duplication; ~Release(){ duplication->ReleaseFrame(); } } release{duplication_.Get()};
    if (info.LastMouseUpdateTime.QuadPart != 0) {
        if (info.PointerPosition.Visible) {
            cursorEmbedded_ = false;
        } else {
            CURSORINFO ci{sizeof(ci)};
            cursorEmbedded_ = !showCursor && GetCursorInfo(&ci) && (ci.flags & CURSOR_SHOWING) != 0;
        }
    }
    captureTimeNs_ = mediaQpcNs(std::max(info.LastPresentTime.QuadPart, info.LastMouseUpdateTime.QuadPart));
    ComPtr<ID3D11Texture2D> texture;
    if (!setHrError(resource.As(&texture), "Desktop texture", err)) return CaptureResult::Error;
    D3D11_TEXTURE2D_DESC frameDesc{};
    texture->GetDesc(&frameDesc);
    const FrameDims expected = dxgiOrientedDims(
        bounds_.right - bounds_.left, bounds_.bottom - bounds_.top, static_cast<uint32_t>(duplicationRotation_));
    if (int(frameDesc.Width) != expected.width || int(frameDesc.Height) != expected.height) {
        return CaptureResult::Recreate;
    }
    if (lastFrame_) {
        D3D11_TEXTURE2D_DESC cached{};
        lastFrame_->GetDesc(&cached);
        if (cached.Width != frameDesc.Width || cached.Height != frameDesc.Height || cached.Format != frameDesc.Format) {
            lastFrameSrv_.Reset();
            lastFrame_.Reset();
        }
    }
    if (!lastFrame_) {
        D3D11_TEXTURE2D_DESC desc = frameDesc;
        desc.MiscFlags = 0;
        device_->CreateTexture2D(&desc, nullptr, &lastFrame_);
    }
    if (lastFrame_) context_->CopyResource(lastFrame_.Get(), texture.Get());
    lastShowCursor_ = showCursor;
    DXGI_MODE_ROTATION frameRotation = duplicationRotation_;
    ID3D11Texture2D* frame = showCursor
        ? compositeCursor(lastFrame_ ? lastFrame_.Get() : texture.Get(), frameRotation)
        : texture.Get();
    if (!convert(frame, err, frameRotation))
        return CaptureResult::Error;
    received_ = true;
    secureDupDeadline_ = 0;
    fallbackDupDeadline_ = 0;
    triedBorderedBridge_ = false;
    triedBorderedWgc_ = false;
    return CaptureResult::Frame;
}
} // namespace tv
