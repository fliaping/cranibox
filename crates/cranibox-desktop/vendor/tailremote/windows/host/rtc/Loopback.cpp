#include "Loopback.h"
#include "media/MediaClock.h"
#include "media/Desktop.h"
#include "media_clock.h"
#include <audioclient.h>
#include <avrt.h>
#include <mmdeviceapi.h>
#include "TailOpus.h"
#include "tailrtc.h"
#include <atomic>
#include <cstdio>
#include <new>
#include <array>
#include <algorithm>

namespace tv {
namespace {
class MmcssGuard final {
public:
    MmcssGuard() {
        DWORD taskIndex = 0;
        handle_ = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIndex);
        if (!handle_) handle_ = AvSetMmThreadCharacteristicsW(L"Audio", &taskIndex);
    }
    ~MmcssGuard() {
        if (handle_) AvRevertMmThreadCharacteristics(handle_);
    }
    MmcssGuard(const MmcssGuard&) = delete;
    MmcssGuard& operator=(const MmcssGuard&) = delete;

private:
    HANDLE handle_ = nullptr;
};

class DefaultRenderWatcher final : public IMMNotificationClient {
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == __uuidof(IMMNotificationClient)) {
            *ppv = static_cast<IMMNotificationClient*>(this);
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
        const ULONG n = refs_.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (n == 0) delete this;
        return n;
    }

    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR, DWORD) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override { return S_OK; }

    HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow flow, ERole role, LPCWSTR) override {
        if (flow == eRender && role == eConsole) {
            changed_.store(true, std::memory_order_release);
        }
        return S_OK;
    }

    bool changed() const { return changed_.load(std::memory_order_acquire); }
    void consumeChange() { changed_.exchange(false, std::memory_order_acq_rel); }

private:
    std::atomic<ULONG> refs_{1};
    std::atomic_bool changed_{false};
};
} // namespace

bool Loopback::start(PacketCallback onPacket) {
    if (running_.load(std::memory_order_relaxed)) return true;
    HANDLE readyEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!readyEvent) return false;
    struct EventGuard {
        HANDLE h;
        ~EventGuard() { if (h) CloseHandle(h); }
    } eventGuard{readyEvent};
    bool readyOk = false;
    thread_ = std::jthread([this, onPacket = std::move(onPacket), readyEvent, &readyOk](std::stop_token stop) mutable {
        MmcssGuard mmcss;
        auto init = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        bool signaled = false;
        auto signalReady = [&](bool ok) {
            if (!signaled) {
                readyOk = ok;
                signaled = true;
                SetEvent(readyEvent);
            }
        };
        auto checkAudio = [&](HRESULT hr, const char* op) -> bool {
            if (SUCCEEDED(hr)) return true;
            std::fprintf(stderr, "WASAPI: %s\n", formatHr(hr, op).c_str());
            return false;
        };
        TailOpusEncoder* encoder = tailopus_create(48000, 2, 128000);
        if (!encoder) {
            std::fprintf(stderr, "WASAPI: Opus CELT encoder initialization failed\n");
        } else {
            WAVEFORMATEX fmt{WAVE_FORMAT_PCM, 2, 48000, 192000, 4, 16, 0};
            constexpr size_t kFrameSamples = 960; // 20 ms at 48 kHz
            constexpr size_t kFrameInts = kFrameSamples * 2; // stereo
            std::array<int16_t, kFrameInts> pending{};
            size_t accumFrames = 0;
            uint8_t opusBuf[TAILRTC_AUDIO_MAX_PAYLOAD];
            tr_media_audio_rtp_clock_t rtpClock{};
            uint64_t expectedPosition = 0;
            bool hasPosition = false;

            running_.store(true, std::memory_order_release);

            {
                ComPtr<IMMDeviceEnumerator> endpoints;
                ComPtr<DefaultRenderWatcher> watcher;
                bool watcherRegistered = false;
                auto resetMonitor = [&]() {
                    if (watcherRegistered && endpoints && watcher) {
                        endpoints->UnregisterEndpointNotificationCallback(watcher.Get());
                        watcherRegistered = false;
                    }
                    watcher.Reset();
                    endpoints.Reset();
                };
                struct MonitorGuard {
                    decltype(resetMonitor)& reset;
                    ~MonitorGuard() { reset(); }
                } monitorGuard{resetMonitor};

                while (!stop.stop_requested()) {
                    bool switched = false;
                    HRESULT lastHr = S_OK;
                    auto trackAudio = [&](HRESULT hr, const char* op) -> bool {
                        lastHr = hr;
                        return checkAudio(hr, op);
                    };

                    if (!endpoints) {
                        if (trackAudio(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&endpoints)), "Audio endpoints")) {
                            watcher.Attach(new (std::nothrow) DefaultRenderWatcher());
                            if (watcher && checkAudio(endpoints->RegisterEndpointNotificationCallback(watcher.Get()), "Register audio device watcher")) {
                                watcherRegistered = true;
                            }
                        }
                    }

                    if (endpoints) {
                        ComPtr<IMMDevice> speaker;
                        ComPtr<IAudioClient> audio;
                        ComPtr<IAudioCaptureClient> capture;

                        if (watcher) watcher->consumeChange();
                        if (trackAudio(endpoints->GetDefaultAudioEndpoint(eRender, eConsole, &speaker), "Default speaker") &&
                            trackAudio(speaker->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void**)audio.GetAddressOf()), "Activate loopback") &&
                            trackAudio(audio->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK |
                                AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                                200000, 0, &fmt, nullptr), "Initialize system audio") &&
                            trackAudio(audio->GetService(IID_PPV_ARGS(&capture)), "Loopback capture service") &&
                            trackAudio(audio->Start(), "Start system audio")) {
                            signalReady(true);
                            accumFrames = 0;
                            rtpClock.anchored = 0;
                            hasPosition = false;

                            while (!stop.stop_requested()) {
                                if (watcher && watcher->changed()) {
                                    switched = true;
                                    break;
                                }
                                UINT32 size = 0;
                                if (!trackAudio(capture->GetNextPacketSize(&size), "Read audio endpoint")) break;
                                if (!size) { Sleep(3); continue; }
                                BYTE* data = nullptr;
                                DWORD flags = 0;
                                UINT64 position = 0, qpc100ns = 0;
                                if (!trackAudio(capture->GetBuffer(&data, &size, &flags, &position, &qpc100ns), "Read system audio")) break;
                                const bool hasValidTs = !(flags & AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR) && qpc100ns > 0;
                                const uint64_t posDiff = hasPosition
                                    ? (position >= expectedPosition ? position - expectedPosition : expectedPosition - position)
                                    : 0ULL;
                                const bool discontinuity =
                                    (flags & AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY) != 0 ||
                                    posDiff > TR_AUDIO_MAX_DRIFT_SAMPLES;
                                const uint32_t bufferTs = mediaRtpTimestamp(
                                    hasValidTs ? qpc100ns * 100ULL : mediaNowNs(), 48000);
                                if (tr_media_audio_rtp_sync(&rtpClock, bufferTs, hasValidTs ? 1 : 0,
                                                            static_cast<uint32_t>(accumFrames),
                                                            static_cast<uint32_t>(kFrameSamples),
                                                            discontinuity ? 1 : 0)) {
                                    accumFrames = 0;
                                }
                                size_t offset = 0;
                                while (offset < size) {
                                    const size_t take = std::min(kFrameSamples - accumFrames, size_t(size) - offset);
                                    auto* dst = pending.data() + accumFrames * 2;
                                    if (flags & AUDCLNT_BUFFERFLAGS_SILENT) {
                                        std::fill_n(dst, take * 2, int16_t{0});
                                    } else {
                                        std::copy_n(reinterpret_cast<const int16_t*>(data) + offset * 2, take * 2, dst);
                                    }
                                    accumFrames += take;
                                    offset += take;
                                    if (accumFrames == kFrameSamples) {
                                        const uint32_t packetTs = tr_media_audio_rtp_commit(
                                            &rtpClock, static_cast<uint32_t>(kFrameSamples));
                                        int encoded = tailopus_encode_i16(encoder, pending.data(), int(kFrameSamples),
                                                                          opusBuf, int(sizeof(opusBuf)));
                                        if (encoded > 0 && onPacket) {
                                            onPacket(opusBuf, static_cast<size_t>(encoded), packetTs);
                                        }
                                        accumFrames = 0;
                                    }
                                }
                                expectedPosition = position + size;
                                hasPosition = true;
                                capture->ReleaseBuffer(size);
                            }
                            audio->Stop();
                            accumFrames = 0;
                        } else {
                            signalReady(true);
                        }
                    } else {
                        signalReady(true);
                    }

                    if (lastHr == AUDCLNT_E_SERVICE_NOT_RUNNING || HRESULT_FACILITY(lastHr) == FACILITY_RPC) {
                        resetMonitor();
                    }

                    if (switched) continue;
                    for (int i = 0; i < 10 && !stop.stop_requested(); ++i) {
                        if (i >= 1 && watcher && watcher->changed()) break;
                        Sleep(50);
                    }
                }
            }
        }
        signalReady(false);
        if (encoder) tailopus_destroy(encoder);
        running_.store(false, std::memory_order_release);
        if (SUCCEEDED(init)) CoUninitialize();
    });
    WaitForSingleObject(readyEvent, INFINITE);
    return readyOk;
}

void Loopback::stop() {
    if (thread_.joinable()) {
        thread_.request_stop();
        thread_.join();
    }
    running_.store(false, std::memory_order_release);
}
} // namespace tv
