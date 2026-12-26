#pragma once

#include "Desktop.h"
#include <objidl.h>
#include <roapi.h>
#include <winstring.h>
#include <windows.foundation.h>
#include <windows.graphics.capture.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <atomic>
#include <cstring>

namespace tv {
class GraphicsCapture {
    using IFramePool = ABI::Windows::Graphics::Capture::IDirect3D11CaptureFramePool;
    using IFramePoolStatics2 = ABI::Windows::Graphics::Capture::IDirect3D11CaptureFramePoolStatics2;
    using ICaptureItem = ABI::Windows::Graphics::Capture::IGraphicsCaptureItem;
    using ICaptureFrame = ABI::Windows::Graphics::Capture::IDirect3D11CaptureFrame;
    using ICaptureSession = ABI::Windows::Graphics::Capture::IGraphicsCaptureSession;
    using ICaptureSession2 = ABI::Windows::Graphics::Capture::IGraphicsCaptureSession2;
    using ICaptureSession3 = ABI::Windows::Graphics::Capture::IGraphicsCaptureSession3;
    using IFrameArrivedHandler = ABI::Windows::Foundation::ITypedEventHandler<
        ABI::Windows::Graphics::Capture::Direct3D11CaptureFramePool*, IInspectable*>;

    class FrameArrivedHandler final : public IFrameArrivedHandler, public IAgileObject {
        std::atomic<ULONG> refs_{1};
        HANDLE event_;
    public:
        explicit FrameArrivedHandler(HANDLE ev) : event_(ev) {}
        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
            if (!ppv) return E_POINTER;
            if (riid == __uuidof(IUnknown) || riid == __uuidof(IFrameArrivedHandler)) {
                *ppv = static_cast<IFrameArrivedHandler*>(this);
                AddRef();
                return S_OK;
            }
            if (riid == __uuidof(IAgileObject)) {
                *ppv = static_cast<IAgileObject*>(this);
                AddRef();
                return S_OK;
            }
            *ppv = nullptr;
            return E_NOINTERFACE;
        }
        ULONG STDMETHODCALLTYPE AddRef() override {
            return refs_.fetch_add(1, std::memory_order_relaxed) + 1;
        }
        ULONG STDMETHODCALLTYPE Release() override {
            ULONG n = refs_.fetch_sub(1, std::memory_order_acq_rel) - 1;
            if (n == 0) delete this;
            return n;
        }
        HRESULT STDMETHODCALLTYPE Invoke(IFramePool*, IInspectable*) override {
            if (event_) SetEvent(event_);
            return S_OK;
        }
    };

    ComPtr<IFramePool> pool_;
    ComPtr<ICaptureSession> session_;
    HANDLE frameEvent_ = nullptr;
    EventRegistrationToken frameArrivedToken_{};
    bool hasToken_ = false;
    bool cursorEnabled_ = false;

    static void closeClosable(IUnknown* obj) noexcept {
        if (!obj) return;
        ComPtr<ABI::Windows::Foundation::IClosable> closable;
        if (SUCCEEDED(obj->QueryInterface(IID_PPV_ARGS(&closable))) && closable) {
            closable->Close();
        }
    }

    void cleanup() noexcept {
        if (pool_ && hasToken_) {
            pool_->remove_FrameArrived(frameArrivedToken_);
            frameArrivedToken_ = {};
            hasToken_ = false;
        }
        if (session_) {
            closeClosable(session_.Get());
            session_.Reset();
        }
        if (pool_) {
            closeClosable(pool_.Get());
            pool_.Reset();
        }
        if (frameEvent_) {
            CloseHandle(frameEvent_);
            frameEvent_ = nullptr;
        }
    }

    GraphicsCapture() = default;

    bool init(HMONITOR monitor, ID3D11Device* device, HWND window, bool showCursor, bool requireBorderless,
              std::string* err, bool* unsupportedOut = nullptr, bool hdr = false) {
        if (unsupportedOut) *unsupportedOut = false;
        cursorEnabled_ = showCursor;
        auto fail = [&](const char* op, HRESULT hr) {
            setHrError(hr, op, err);
            cleanup();
            return false;
        };

        HSTRING_HEADER itemClassHdr{};
        HSTRING itemClass = nullptr;
        HRESULT hr = WindowsCreateStringReference(
            RuntimeClass_Windows_Graphics_Capture_GraphicsCaptureItem,
            static_cast<UINT32>(wcslen(RuntimeClass_Windows_Graphics_Capture_GraphicsCaptureItem)),
            &itemClassHdr, &itemClass);
        if (FAILED(hr)) return fail("WGC item class string", hr);

        ComPtr<IGraphicsCaptureItemInterop> interop;
        hr = RoGetActivationFactory(itemClass, IID_PPV_ARGS(&interop));
        if (FAILED(hr)) {
            if (unsupportedOut && hr == REGDB_E_CLASSNOTREG) *unsupportedOut = true;
            return fail("WGC activation factory", hr);
        }

        ComPtr<ICaptureItem> item;
        if (window) hr = interop->CreateForWindow(window, IID_PPV_ARGS(&item));
        else hr = interop->CreateForMonitor(monitor, IID_PPV_ARGS(&item));
        if (FAILED(hr) || !item) return fail("WGC create capture item", FAILED(hr) ? hr : E_FAIL);

        ComPtr<IDXGIDevice> dxgi;
        hr = device->QueryInterface(IID_PPV_ARGS(&dxgi));
        if (FAILED(hr)) return fail("WGC QueryInterface IDXGIDevice", hr);

        ComPtr<IInspectable> inspectable;
        hr = CreateDirect3D11DeviceFromDXGIDevice(dxgi.Get(), &inspectable);
        if (FAILED(hr) || !inspectable) return fail("WGC CreateDirect3D11DeviceFromDXGIDevice", FAILED(hr) ? hr : E_FAIL);

        ComPtr<ABI::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice> d3dDevice;
        hr = inspectable.As(&d3dDevice);
        if (FAILED(hr)) return fail("WGC IDirect3DDevice", hr);

        ABI::Windows::Graphics::SizeInt32 size{};
        hr = item->get_Size(&size);
        if (FAILED(hr)) return fail("WGC item size", hr);

        HSTRING_HEADER poolClassHdr{};
        HSTRING poolClass = nullptr;
        hr = WindowsCreateStringReference(
            RuntimeClass_Windows_Graphics_Capture_Direct3D11CaptureFramePool,
            static_cast<UINT32>(wcslen(RuntimeClass_Windows_Graphics_Capture_Direct3D11CaptureFramePool)),
            &poolClassHdr, &poolClass);
        if (FAILED(hr)) return fail("WGC pool class string", hr);

        ComPtr<IFramePoolStatics2> poolStatics;
        hr = RoGetActivationFactory(poolClass, IID_PPV_ARGS(&poolStatics));
        if (FAILED(hr)) {
            if (unsupportedOut && hr == REGDB_E_CLASSNOTREG) *unsupportedOut = true;
            return fail("WGC pool factory", hr);
        }

        const auto pixelFormat = hdr
            ? ABI::Windows::Graphics::DirectX::DirectXPixelFormat_R16G16B16A16Float
            : ABI::Windows::Graphics::DirectX::DirectXPixelFormat_B8G8R8A8UIntNormalized;
        hr = poolStatics->CreateFreeThreaded(
            d3dDevice.Get(),
            pixelFormat,
            2, size, &pool_);
        if (FAILED(hr) || !pool_) return fail("WGC CreateFreeThreaded", FAILED(hr) ? hr : E_FAIL);

        hr = pool_->CreateCaptureSession(item.Get(), &session_);
        if (FAILED(hr) || !session_) return fail("WGC CreateCaptureSession", FAILED(hr) ? hr : E_FAIL);

        ComPtr<ICaptureSession2> session2;
        ComPtr<ICaptureSession3> session3;
        const bool hasCursorCtrl = SUCCEEDED(session_.As(&session2)) && session2;
        const bool hasBorderCtrl = SUCCEEDED(session_.As(&session3)) && session3;
        if (requireBorderless && (!hasCursorCtrl || !hasBorderCtrl)) {
            if (unsupportedOut) *unsupportedOut = true;
            if (err) *err = "WGC borderless cursor control unavailable";
            cleanup();
            return false;
        }
        if (hasCursorCtrl) {
            hr = session2->put_IsCursorCaptureEnabled(showCursor ? TRUE : FALSE);
            if (FAILED(hr)) return fail("WGC IsCursorCaptureEnabled", hr);
        }
        if (hasBorderCtrl) {
            hr = session3->put_IsBorderRequired(FALSE);
            if (FAILED(hr)) return fail("WGC IsBorderRequired", hr);
        }

        frameEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!frameEvent_) {
            if (err) *err = "WGC CreateEventW failed";
            cleanup();
            return false;
        }
        ComPtr<IFrameArrivedHandler> handler;
        handler.Attach(static_cast<IFrameArrivedHandler*>(new FrameArrivedHandler(frameEvent_)));
        hr = pool_->add_FrameArrived(handler.Get(), &frameArrivedToken_);
        if (FAILED(hr)) return fail("WGC add_FrameArrived", hr);
        hasToken_ = true;

        hr = session_->StartCapture();
        if (FAILED(hr)) return fail("WGC StartCapture", hr);
        return true;
    }

public:
    GraphicsCapture(const GraphicsCapture&) = delete;
    GraphicsCapture& operator=(const GraphicsCapture&) = delete;

    static std::unique_ptr<GraphicsCapture> create(HMONITOR monitor, ID3D11Device* device, HWND window = nullptr,
                                                   bool showCursor = false, bool requireBorderless = false,
                                                   std::string* err = nullptr, bool* unsupportedOut = nullptr,
                                                   bool hdr = false) {
        std::unique_ptr<GraphicsCapture> cap(new GraphicsCapture());
        if (!cap->init(monitor, device, window, showCursor, requireBorderless, err, unsupportedOut, hdr)) return nullptr;
        return cap;
    }

    void setCursor(bool enabled) noexcept {
        if (cursorEnabled_ == enabled) return;
        cursorEnabled_ = enabled;
        if (!session_) return;
        ComPtr<ICaptureSession2> session2;
        if (SUCCEEDED(session_.As(&session2)) && session2) {
            session2->put_IsCursorCaptureEnabled(enabled ? TRUE : FALSE);
        }
    }

    template<class F>
    bool read(unsigned timeout, F convert, bool* errorOut = nullptr, std::string* err = nullptr) {
        if (errorOut) *errorOut = false;
        auto tryRead = [&]() -> bool {
            ComPtr<ICaptureFrame> frame;
            HRESULT hr = pool_->TryGetNextFrame(&frame);
            if (FAILED(hr)) {
                if (errorOut) *errorOut = true;
                setHrError(hr, "WGC TryGetNextFrame", err);
                return false;
            }
            if (!frame) return false;
            // Drain queued frames and keep the newest one.
            for (;;) {
                ComPtr<ICaptureFrame> newer;
                hr = pool_->TryGetNextFrame(&newer);
                if (FAILED(hr)) {
                    closeClosable(frame.Get());
                    if (errorOut) *errorOut = true;
                    setHrError(hr, "WGC TryGetNextFrame", err);
                    return false;
                }
                if (!newer) break;
                closeClosable(frame.Get());
                frame = std::move(newer);
            }
            ComPtr<ABI::Windows::Graphics::DirectX::Direct3D11::IDirect3DSurface> surface;
            hr = frame->get_Surface(&surface);
            if (FAILED(hr) || !surface) {
                closeClosable(frame.Get());
                if (errorOut) *errorOut = true;
                setHrError(FAILED(hr) ? hr : E_FAIL, "WGC frame surface", err);
                return false;
            }
            ComPtr<Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess> access;
            hr = surface.As(&access);
            if (FAILED(hr) || !access) {
                closeClosable(frame.Get());
                if (errorOut) *errorOut = true;
                setHrError(FAILED(hr) ? hr : E_FAIL, "WGC surface DXGI access", err);
                return false;
            }
            ComPtr<ID3D11Texture2D> texture;
            hr = access->GetInterface(IID_PPV_ARGS(&texture));
            if (FAILED(hr) || !texture) {
                closeClosable(frame.Get());
                if (errorOut) *errorOut = true;
                setHrError(FAILED(hr) ? hr : E_FAIL, "WGC surface texture", err);
                return false;
            }
            ABI::Windows::Graphics::SizeInt32 contentSize{};
            hr = frame->get_ContentSize(&contentSize);
            if (FAILED(hr)) {
                closeClosable(frame.Get());
                if (errorOut) *errorOut = true;
                setHrError(hr, "WGC frame ContentSize", err);
                return false;
            }
            convert(texture.Get(), contentSize);
            closeClosable(frame.Get());
            return true;
        };

        if (tryRead()) return true;
        if ((errorOut && *errorOut) || timeout == 0) return false;
        const ULONGLONG end = GetTickCount64() + timeout;
        while (true) {
            const ULONGLONG now = GetTickCount64();
            if (now >= end) break;
            const DWORD remaining = static_cast<DWORD>(end - now);
            const DWORD wait = WaitForSingleObject(frameEvent_, remaining);
            if (tryRead()) return true;
            if ((errorOut && *errorOut) || wait != WAIT_OBJECT_0) break;
        }
        return false;
    }

    ~GraphicsCapture() {
        cleanup();
    }
};
} // namespace tv
