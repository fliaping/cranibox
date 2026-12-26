#pragma once

#include <cstdint>

namespace tv::vdd::policy {

constexpr uint32_t sanitizeXmlRefreshRate(uint32_t preferredHz) {
    return (preferredHz >= 24u && preferredHz <= 480u) ? preferredHz : 60u;
}

constexpr bool isBetterRefreshRate(uint32_t candidateHz, uint32_t bestHz, bool hasBest, uint32_t preferredHz) {
    if (!hasBest) return true;
    if (candidateHz <= 1u) return false;
    if (bestHz <= 1u) return true;
    if (preferredHz > 1u) {
        const uint32_t candDist = candidateHz > preferredHz ? (candidateHz - preferredHz) : (preferredHz - candidateHz);
        const uint32_t bestDist = bestHz > preferredHz ? (bestHz - preferredHz) : (preferredHz - bestHz);
        if (candDist != bestDist) return candDist < bestDist;
        return candidateHz > bestHz;
    }
    if (candidateHz == 60u && bestHz != 60u) return true;
    if (bestHz == 60u) return false;
    return candidateHz > bestHz;
}

constexpr bool isCurrentModeSatisfactory(uint32_t curW, uint32_t curH, uint32_t curHz,
                                         uint32_t targetW, uint32_t targetH, uint32_t preferredHz) {
    return curW == targetW && curH == targetH && (preferredHz <= 1u || curHz == preferredHz);
}

} // namespace tv::vdd::policy
