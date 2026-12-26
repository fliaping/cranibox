#pragma once
#include <windows.h>
#include <array>
#include <cstdint>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <thread>

namespace tv {
using TextFocusFrame = std::array<uint8_t, 6>;
TextFocusFrame readTextFocus(RECT bounds);
class TextFocusProbe {
public:
    explicit TextFocusProbe(std::function<void(const TextFocusFrame&)> completion);
    ~TextFocusProbe();
    void request(RECT bounds);
    void cancel();
    void stop();
private:
    void run();
    std::function<void(const TextFocusFrame&)> completion_;
    std::mutex mutex_;
    std::condition_variable wake_;
    bool stop_ = false;
    uint64_t generation_ = 0;
    bool pending_ = false;
    RECT bounds_{};
    std::chrono::steady_clock::time_point deadline_{};
    std::thread worker_;
};
}
