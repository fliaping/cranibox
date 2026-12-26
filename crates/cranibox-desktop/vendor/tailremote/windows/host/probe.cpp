#include "media/Encoder.h"
#include <roapi.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <string_view>
#include <thread>

int main(int argc, char** argv) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    HRESULT hrInit = RoInitialize(RO_INIT_MULTITHREADED);
    struct RoGuard { bool ok; ~RoGuard() { if (ok) RoUninitialize(); } } roGuard{SUCCEEDED(hrInit)};
    const bool allGpus = argc >= 2 && std::string_view(argv[1]) == "--all-gpus";
    if (allGpus) {
        tv::ComPtr<IDXGIFactory1> factory;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return 1;
        for (UINT i = 0;; ++i) {
            tv::ComPtr<IDXGIAdapter1> adapter;
            if (factory->EnumAdapters1(i, &adapter) != S_OK) break;
            DXGI_ADAPTER_DESC1 desc{};
            adapter->GetDesc1(&desc);
            if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) continue;
            tv::ComPtr<ID3D11Device> dev;
            if (FAILED(D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                                         D3D11_CREATE_DEVICE_VIDEO_SUPPORT, nullptr, 0,
                                         D3D11_SDK_VERSION, &dev, nullptr, nullptr))) continue;
            D3D11_TEXTURE2D_DESC td{};
            td.Width = 1920; td.Height = 1080; td.MipLevels = 1; td.ArraySize = 1;
            td.Format = DXGI_FORMAT_NV12; td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_DEFAULT;
            tv::ComPtr<ID3D11Texture2D> tex;
            if (FAILED(dev->CreateTexture2D(&td, nullptr, &tex))) continue;
            for (const char* backend : {"h264_mf", "hevc_mf"}) {
                tv::Encoder enc;
                std::string err;
                if (!enc.open(dev.Get(), backend, 1920, 1080, 60, 6000000, nullptr, &err)) {
                    std::fprintf(stderr, "GPU%u [%ls] %s: %s\n", i, desc.Description, backend, err.c_str());
                    continue;
                }
                int packets = 0, keys = 0;
                size_t totalBytes = 0;
                std::vector<double> elapsed;
                using Clock = std::chrono::steady_clock;
                std::array<Clock::time_point, 60> submitted;
                bool ok = true;
                for (int n = 0; n < 60; ++n) {
                    submitted[n] = Clock::now();
                    if (!enc.encode(tex.Get(), n * 1500, n % 30 == 0, [&](const tv::EncodedPacket& p) {
                        packets++;
                        totalBytes += p.size;
                        if (p.pts >= 0 && p.pts <= n * 1500 && p.pts % 1500 == 0)
                            elapsed.push_back(std::chrono::duration<double, std::milli>(Clock::now() - submitted[p.pts / 1500]).count());
                        if (p.key) keys++;
                    }, &err)) {
                        std::fprintf(stderr, "GPU%u [%ls] %s: %s\n", i, desc.Description, backend, err.c_str());
                        ok = false;
                        break;
                    }
                }
                if (!ok) continue;
                std::sort(elapsed.begin(), elapsed.end());
                double med = elapsed.empty() ? 0 : elapsed[elapsed.size() / 2];
                double p95 = elapsed.empty() ? 0 : elapsed[(95 * elapsed.size() + 99) / 100 - 1];
                std::printf("GPU%u [%ls] %s (%s) 1920x1080 packets=%d keys=%d bytes=%zu median_ms=%.2f p95_ms=%.2f\n",
                            i, desc.Description, backend, enc.friendlyName().c_str(), packets, keys, totalBytes, med, p95);
            }
        }
        return 0;
    }
    int successes = 0;
    int tested = 0;
    std::string dispErr;
    auto dispList = tv::displays(&dispErr);
    if (!dispErr.empty()) {
        std::fprintf(stderr, "%s\n", dispErr.c_str());
        return 1;
    }
    for (const auto& display : dispList) {
        ++tested;
        bool any = false;
        for (auto codec : {tv::VideoCodec::H264, tv::VideoCodec::H265})
        for (const auto& name : tv::encoders(display.vendor, codec)) {
            std::string err;
            auto desktop = tv::Desktop::create(display, &err);
            if (!desktop) {
                std::fprintf(stderr, "%s %s: %s\n", display.id.c_str(), name.c_str(), err.c_str());
                continue;
            }
            tv::Encoder encoder;
            if (!encoder.open(desktop->device(), name, desktop->width(), desktop->height(), 60, 6000000, nullptr, &err)) {
                std::fprintf(stderr, "%s %s: %s\n", display.id.c_str(), name.c_str(), err.c_str());
                continue;
            }
            if (!desktop->capture(2500, false, &err)) {
                std::fprintf(stderr, "%s %s: %s\n", display.id.c_str(), name.c_str(),
                             err.empty() ? "Desktop frame timed out" : err.c_str());
                continue;
            }
            int packets = 0, keys = 0;
            using Clock = std::chrono::steady_clock;
            std::array<Clock::time_point, 60> submitted;
            std::vector<double> elapsed;
            auto start = Clock::now();
            bool ok = true;
            for (int n = 0; n < 60; ++n) {
                std::this_thread::sleep_until(start + std::chrono::microseconds(n * 1000000 / 60));
                if (n) {
                    auto capRes = desktop->captureFrame(0, false, &err);
                    if (capRes == tv::CaptureResult::Error) {
                        std::fprintf(stderr, "%s %s: %s\n", display.id.c_str(), name.c_str(), err.c_str());
                        ok = false;
                        break;
                    }
                }
                submitted[n] = Clock::now();
                if (!encoder.encode(desktop->texture(), n * 1500, n % 30 == 0, [&](const tv::EncodedPacket& p) {
                    packets++;
                    if (p.pts >= 0 && p.pts <= n * 1500 && p.pts % 1500 == 0)
                        elapsed.push_back(std::chrono::duration<double, std::milli>(Clock::now() - submitted[p.pts / 1500]).count());
                    if (p.key) keys++;
                }, &err)) {
                    std::fprintf(stderr, "%s %s: %s\n", display.id.c_str(), name.c_str(), err.c_str());
                    ok = false;
                    break;
                }
            }
            if (!ok) continue;
            if (packets < 30 || keys < 2) {
                std::fprintf(stderr, "%s %s: No continuous stream with requested keyframes\n", display.id.c_str(), name.c_str());
                continue;
            }
            if (elapsed.empty()) {
                std::fprintf(stderr, "%s %s: No matching output timestamps\n", display.id.c_str(), name.c_str());
                continue;
            }
            std::sort(elapsed.begin(), elapsed.end());
            std::printf("%s %s %dx%d packets=%d keys=%d median_ms=%.2f p95_ms=%.2f\n", display.id.c_str(), name.c_str(),
                        desktop->width(), desktop->height(), packets, keys, elapsed[elapsed.size() / 2], elapsed[(95 * elapsed.size() + 99) / 100 - 1]);
            any = true;
        }
        if (any) ++successes;
    }
    return tested && successes == tested ? 0 : 1;
}
