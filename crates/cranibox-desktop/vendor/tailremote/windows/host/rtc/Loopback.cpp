#include "Loopback.h"
#include "media/Desktop.h"
#include <audioclient.h>
#include <mmdeviceapi.h>
#include "TailOpus.h"
#include <cstdio>
#include <vector>

namespace tv {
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
            std::vector<int16_t> pending;
            pending.reserve(kFrameInts * 4);
            uint8_t opusBuf[480];
            LARGE_INTEGER qpcFreq{};
            QueryPerformanceFrequency(&qpcFreq);
            const uint64_t freq = (qpcFreq.QuadPart > 0) ? static_cast<uint64_t>(qpcFreq.QuadPart) : 10000000ULL;
            auto wallRtpTs48k = [freq]() -> uint32_t {
                LARGE_INTEGER now{};
                QueryPerformanceCounter(&now);
                const uint64_t c = static_cast<uint64_t>(now.QuadPart);
                return static_cast<uint32_t>((c / freq) * 48000ULL + ((c % freq) * 48000ULL) / freq);
            };
            bool hasTs = false;
            uint32_t rtpTs48k = 0;

            running_.store(true, std::memory_order_release);

            while (!stop.stop_requested()) {
                {
                    ComPtr<IMMDeviceEnumerator> endpoints;
                    ComPtr<IMMDevice> speaker;
                    ComPtr<IAudioClient> audio;
                    ComPtr<IAudioCaptureClient> capture;

                    if (checkAudio(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&endpoints)), "Audio endpoints") &&
                        checkAudio(endpoints->GetDefaultAudioEndpoint(eRender, eConsole, &speaker), "Default speaker") &&
                        checkAudio(speaker->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void**)audio.GetAddressOf()), "Activate loopback") &&
                        checkAudio(audio->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK |
                            AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                            200000, 0, &fmt, nullptr), "Initialize system audio") &&
                        checkAudio(audio->GetService(IID_PPV_ARGS(&capture)), "Loopback capture service") &&
                        checkAudio(audio->Start(), "Start system audio")) {
                        signalReady(true);
                        pending.clear();

                        while (!stop.stop_requested()) {
                            UINT32 size = 0;
                            if (!checkAudio(capture->GetNextPacketSize(&size), "Read audio endpoint")) break;
                            if (!size) { Sleep(3); continue; }
                            BYTE* data = nullptr;
                            DWORD flags = 0;
                            if (!checkAudio(capture->GetBuffer(&data, &size, &flags, nullptr, nullptr), "Read system audio")) break;
                            const size_t samples = size_t(size) * 2;
                            if (flags & AUDCLNT_BUFFERFLAGS_SILENT) {
                                pending.insert(pending.end(), samples, 0);
                            } else {
                                pending.insert(pending.end(), reinterpret_cast<const int16_t*>(data),
                                               reinterpret_cast<const int16_t*>(data) + samples);
                            }
                            capture->ReleaseBuffer(size);

                            size_t used = 0;
                            while (pending.size() - used >= kFrameInts) {
                                const uint32_t wallTs = wallRtpTs48k();
                                if (!hasTs) {
                                    rtpTs48k = wallTs;
                                    hasTs = true;
                                } else {
                                    const int32_t drift = static_cast<int32_t>(wallTs - rtpTs48k);
                                    /* Re-sync forward on capture gaps (> 200 ms) while keeping steady 960-tick steps normally */
                                    if (drift > 9600) rtpTs48k = wallTs;
                                }
                                int encoded = tailopus_encode_i16(encoder, pending.data() + used, int(kFrameSamples),
                                                                  opusBuf, int(sizeof(opusBuf)));
                                if (encoded > 0 && onPacket) {
                                    onPacket(opusBuf, static_cast<size_t>(encoded), rtpTs48k);
                                }
                                rtpTs48k += static_cast<uint32_t>(kFrameSamples);
                                used += kFrameInts;
                            }
                            if (used > 0) {
                                pending.erase(pending.begin(), pending.begin() + used);
                            }
                        }
                        audio->Stop();
                    } else {
                        signalReady(true);
                    }
                }

                for (int i = 0; i < 10 && !stop.stop_requested(); ++i) Sleep(50);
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
