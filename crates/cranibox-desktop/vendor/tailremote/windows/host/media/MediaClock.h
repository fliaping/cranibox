#pragma once
#include <windows.h>
#include <cstdint>

namespace tv {
inline uint64_t mediaQpcNs(int64_t ticks) {
    static const uint64_t frequency = [] {
        LARGE_INTEGER value{};
        QueryPerformanceFrequency(&value);
        return static_cast<uint64_t>(value.QuadPart);
    }();
    const uint64_t value = static_cast<uint64_t>(ticks);
    return (value / frequency) * 1000000000ULL +
           (value % frequency) * 1000000000ULL / frequency;
}
inline uint64_t mediaNowNs() {
    LARGE_INTEGER value{};
    QueryPerformanceCounter(&value);
    return mediaQpcNs(value.QuadPart);
}
inline uint32_t mediaRtpTimestamp(uint64_t ns, uint32_t rate) {
    return static_cast<uint32_t>((ns / 1000000000ULL) * rate +
                                (ns % 1000000000ULL) * rate / 1000000000ULL);
}
}
