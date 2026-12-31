#pragma once

#include "CapturePolicy.h"

#include <d3d11.h>
#include <atomic>
#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace tv {
bool readTrayTextFocus(RECT bounds, std::array<uint8_t, 6>& frame);
void runWgcTrayBridgeServer(const std::atomic_bool& quitting);
enum class BridgeResult { Frame, Timeout, Recreate, Disconnected };

inline constexpr DWORD kWgcBridgeFocusProtocol = 0x31464357;
inline constexpr DWORD kWgcBridgeProtocol = 0x34434757; // WGC4

enum class WgcBridgeStatus : DWORD {
    Starting,
    Ready,
    Unsupported,
    BorderlessUnsupported,
    Recreate,
    Failed,
};

struct WgcBridgeStartRequest {
    DWORD version = kWgcBridgeProtocol;
    LUID adapter{};
    UINT width{}, height{};
    DWORD cursor{};
    DWORD hdr{};
    DWORD requireBorderless = 1;
    wchar_t display[CCHDEVICENAME]{};
};

struct WgcBridgeReply {
    WgcBridgeStatus status = WgcBridgeStatus::Unsupported;
    GUID resources{};
};

static_assert(sizeof(WgcBridgeStartRequest) == 96 && sizeof(WgcBridgeReply) == 20);

inline bool isValidWgcBridgeStartRequest(const WgcBridgeStartRequest& request) noexcept {
    return request.version == kWgcBridgeProtocol &&
           request.width > 0 && request.height > 0 &&
           request.width <= D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION &&
           request.height <= D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION &&
           request.display[CCHDEVICENAME - 1] == 0 &&
           request.cursor <= 1 &&
           request.hdr <= 1 &&
           request.requireBorderless <= 1;
}

inline WgcBridgeStatus mapWgcUnsupportedToBridgeStatus(WgcUnsupportedReason reason) noexcept {
    switch (reason) {
        case WgcUnsupportedReason::Unavailable:
            return WgcBridgeStatus::Unsupported;
        case WgcUnsupportedReason::BorderlessUnavailable:
            return WgcBridgeStatus::BorderlessUnsupported;
        case WgcUnsupportedReason::None:
        default:
            return WgcBridgeStatus::Failed;
    }
}

inline BridgeConnectStatus mapWgcBridgeReplyStatus(WgcBridgeStatus status) noexcept {
    switch (status) {
        case WgcBridgeStatus::Ready:
            return BridgeConnectStatus::Connected;
        case WgcBridgeStatus::Unsupported:
            return BridgeConnectStatus::Unsupported;
        case WgcBridgeStatus::BorderlessUnsupported:
            return BridgeConnectStatus::BorderlessUnsupported;
        default:
            return BridgeConnectStatus::Transient;
    }
}

class WgcBridgeClient {
public:
    static uint32_t probeServerPid();
    static std::unique_ptr<WgcBridgeClient> connect(ID3D11Device* device, LUID adapter,
        const std::wstring& displayName, UINT width, UINT height, bool showCursor,
        bool hdr = false, BridgeConnectStatus* statusOut = nullptr,
        bool requireBorderless = true);
    ~WgcBridgeClient();
    BridgeResult read(unsigned timeout, bool showCursor, const std::function<bool(ID3D11Texture2D*, uint64_t)>& convert);
private:
    struct State;
    explicit WgcBridgeClient(std::unique_ptr<State> state);
    std::unique_ptr<State> state_;
};
}
