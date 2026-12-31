import CTailRTC
import CTailVision
import Foundation

struct TailVisionStreamBudget {
    var dataSaver: Bool
    var maximum: Int

    func limit(width: Int32, height: Int32, fps: Int) -> Int {
        let limit = tailvision_bitrate_limit(dataSaver, UInt32(clamping: width), UInt32(clamping: height),
                                             UInt16(clamping: fps), UInt32(maximum))
        return max(300_000, Int(limit))
    }
}

extension TailRTCSession {
    static func bitrateCap(_ mbps: Int?) -> Int {
        min(50, max(1, mbps ?? 25)) * 1_000_000
    }

    func setBitrateCap(_ cap: Int) -> Bool {
        stateLock.withLock { state in
            guard state.fixedBenchmarkBitrateBps == nil, state.maxBitrateCapBps != cap else { return false }
            state.maxBitrateCapBps = cap
            if state.targetBitrateBps > cap || (state.pendingBitrateBps ?? 0) > cap {
                state.targetBitrateBps = min(cap, state.targetBitrateBps)
                state.pendingBitrateBps = state.targetBitrateBps
            }
            return true
        }
    }

    func applyBitrateLimit() {
        packetizeLock.withLock {
            guard let packetizeRTC else { return }
            let cap = stateLock.withLock { $0.maxBitrateCapBps }
            tailrtc_set_bitrate_limits(packetizeRTC, 300_000, UInt32(cap))
        }
    }
}
