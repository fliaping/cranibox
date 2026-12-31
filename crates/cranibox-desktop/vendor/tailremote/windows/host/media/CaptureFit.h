#pragma once

#include "../../../shared/capture_fit.h"

#include <cstdint>
#include <string_view>

namespace tv {

struct CaptureLimits {
    int blockSize = 16;
    int64_t maxBlocksPerFrame = 22080;
    int64_t maxBlocksPerSecond = 589824;
    int maxDimension = 4096;
};

struct PixelSize {
    int width = 2;
    int height = 2;
    bool operator==(const PixelSize&) const = default;
};

struct CaptureFitPolicy {
    CaptureLimits limits{};
    int maxWidth = 0;
    int maxHeight = 0;
};

inline bool isValidHevcLevel(int level) {
    return tr_capture_fit_is_valid_hevc_level(level);
}

inline CaptureLimits resolveH264Limits(std::string_view profileLevelId) {
    const tr_capture_limits_t c =
        tr_capture_fit_resolve_h264_n(profileLevelId.data(), profileLevelId.size());
    return {c.block_size, c.max_blocks_per_frame, c.max_blocks_per_second,
            static_cast<int>(c.max_dimension)};
}

inline CaptureLimits resolveHevcLimits(std::string_view fmtp, int verifiedClientLevel = 0) {
    const tr_capture_limits_t c =
        tr_capture_fit_resolve_hevc_n(fmtp.data(), fmtp.size(), verifiedClientLevel);
    return {c.block_size, c.max_blocks_per_frame, c.max_blocks_per_second,
            static_cast<int>(c.max_dimension)};
}

inline PixelSize fittedPixelSize(int width, int height, int fps, const CaptureLimits& limits,
                                 int maxCaptureWidth = 0, int maxCaptureHeight = 0) {
    const tr_capture_limits_t c = {
        limits.blockSize,
        limits.maxBlocksPerFrame,
        limits.maxBlocksPerSecond,
        limits.maxDimension > 0 ? static_cast<uint32_t>(limits.maxDimension) : 0u
    };
    uint32_t outW = 2u, outH = 2u;
    tr_capture_fit_size(width > 0 ? static_cast<uint32_t>(width) : 2u,
                        height > 0 ? static_cast<uint32_t>(height) : 2u,
                        fps, &c,
                        maxCaptureWidth > 0 ? static_cast<uint32_t>(maxCaptureWidth) : 0u,
                        maxCaptureHeight > 0 ? static_cast<uint32_t>(maxCaptureHeight) : 0u,
                        &outW, &outH);
    return {static_cast<int>(outW), static_cast<int>(outH)};
}

} // namespace tv
