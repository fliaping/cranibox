#pragma once
#include "Desktop.h"
#include "EncoderSelection.h"
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

struct IMFTransform;
struct IMFSample;
struct IMFMediaEventGenerator;
struct IMFDXGIDeviceManager;
struct ICodecAPI;

namespace tv {
enum class VideoCodec { H264, H265 };

struct EncodedPacket {
    const uint8_t* data = nullptr;
    size_t size = 0;
    int64_t pts = 0;
    bool key = false;
};

class Encoder {
public:
    Encoder();
    Encoder(const Encoder&) = delete;
    ~Encoder();

    bool open(ID3D11Device* device, const std::string& backend, int width, int height, int fps, int bitrate,
              ID3D11Device* encodeDevice = nullptr, std::string* err = nullptr,
              H264Profile h264Profile = H264Profile::Baseline);
    using Packet = std::function<void(const EncodedPacket&)>;
    bool encode(ID3D11Texture2D* texture, int64_t pts, bool key, const Packet& callback,
                std::string* err = nullptr, bool isStaticSettle = false);
    bool encodeNv12(const uint8_t* nv12, int64_t pts, bool key, const Packet& callback,
                    std::string* err = nullptr, bool isStaticSettle = false);
    void setBitrate(int bitrate);
    const std::string& friendlyName() const { return friendlyName_; }

private:
    bool submitSample(IMFSample* sample, int64_t pts, bool key, const Packet& callback,
                      std::string* err, bool isStaticSettle);
    bool drainOutput(const Packet& callback, std::string* err);
    void applyBitrate(int bitrate);

    ComPtr<IMFTransform> mft_;
    ComPtr<IMFMediaEventGenerator> events_;
    ComPtr<IMFDXGIDeviceManager> dxgiManager_;
    ComPtr<ICodecAPI> codecApi_;
    ComPtr<ID3D11Device> encodeDevice_;
    ComPtr<ID3D11DeviceContext> context_;
    ComPtr<ID3D11DeviceContext> captureContext_;
    ComPtr<ID3D11Texture2D> staging_;
    std::vector<ComPtr<ID3D11Texture2D>> pool_;
    size_t poolIndex_ = 0;
    struct PtsEntry {
        int64_t mfTime = 0;
        int64_t pts = 0;
        bool valid = false;
    };
    PtsEntry ptsRing_[64]{};
    size_t ptsWrite_ = 0;
    std::string friendlyName_;
    DWORD inStreamId_ = 0;
    DWORD outStreamId_ = 0;
    DWORD outBufferSize_ = 0;
    int width_ = 0;
    int height_ = 0;
    int fps_ = 60;
    int targetBitrate_ = 0;
    int appliedBitrate_ = 0;
    int64_t lastPts_ = 0;
    int64_t lastMfTime_ = 0;
    bool hasLastPts_ = false;
    bool async_ = false;
    bool software_ = false;
    bool vbrRateControl_ = false;
    bool nvencVbr_ = false;
    bool providesSamples_ = false;
    bool pendingNeedInput_ = false;
    bool mfStarted_ = false;
};

std::vector<std::string> encoders(UINT vendor, VideoCodec codec = VideoCodec::H264);
std::unique_ptr<Encoder> selectEncoder(ID3D11Texture2D* sample, UINT vendor, VideoCodec codec, int fps, int bitrate,
                                      std::string& implementation, const std::vector<std::string>& failed,
                                      std::string* err = nullptr,
                                      H264Profile h264Profile = H264Profile::Baseline);
std::unique_ptr<Encoder> selectSoftwareEncoder(int width, int height, VideoCodec codec, int fps, int bitrate,
                                               std::string& implementation, const std::vector<std::string>& failed,
                                               std::string* err = nullptr,
                                               H264Profile h264Profile = H264Profile::Baseline);
bool supportsHardwareHEVC();
} // namespace tv
