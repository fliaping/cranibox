import CTailVision
import Foundation
import VideoToolbox

extension VideoToolboxTailVision {
    private static func property(_ session: VTCompressionSession, _ key: CFString) -> CFTypeRef? {
        var value: CFTypeRef?
        let status = withUnsafeMutablePointer(to: &value) {
            VTSessionCopyProperty(session, key: key, allocator: nil, valueOut: $0)
        }
        return status == noErr ? value : nil
    }

    static func configureMotion(_ session: VTCompressionSession, pixels: Int, fps: Int) {
        guard let rate = property(session, "MaxEncoderPixelRate" as CFString) as? NSNumber,
              !tailvision_has_headroom(UInt64(pixels), MediaCapture.minimumFrameInterval(for: fps).seconds, rate.doubleValue)
        else { return }
        guard let modes = property(session, "SupportedMotionSearchModes" as CFString) as? [[String: Int]]
        else { return }
        var choice = tailvision_motion_mode()
        for mode in modes {
            guard let cache = mode["MotionEstimationCacheMode"], let id = mode["MotionEstimationModeID"],
                  let width = mode["MotionEstimationHorizontalSearchRange"],
                  let height = mode["MotionEstimationVerticalSearchRange"] else { continue }
            tailvision_consider_motion(&choice, Int32(clamping: id), UInt32(clamping: width), UInt32(clamping: height), cache != 0)
        }
        if choice.area > 0 {
            VTSessionSetProperty(session, key: "MotionEstimationSearchMode" as CFString,
                                 value: NSNumber(value: choice.id))
        }
    }

    static func payloadSize(_ block: CMBlockBuffer, bytes: Int) -> Int {
        var offset = 0
        var end = 0
        while bytes - offset >= 6 {
            var length: UInt32 = 0
            guard CMBlockBufferCopyDataBytes(block, atOffset: offset, dataLength: 4, destination: &length) == noErr
            else { return bytes }
            let count = Int(length.bigEndian)
            guard count >= 2, count <= bytes - offset - 4 else { return bytes }
            var header: UInt8 = 0
            guard CMBlockBufferCopyDataBytes(block, atOffset: offset + 4, dataLength: 1, destination: &header) == noErr
            else { return bytes }
            offset += 4 + count
            if header >> 1 & 63 != 38 { end = offset }
        }
        return offset == bytes && end > 0 ? end : bytes
    }

    static func rmsError(_ sample: CMSampleBuffer, peak: Double) -> Double? {
        guard #available(macOS 14.4, *),
              let array = CMSampleBufferGetSampleAttachmentsArray(sample, createIfNecessary: false),
              CFArrayGetCount(array) > 0, let first = CFArrayGetValueAtIndex(array, 0) else { return nil }
        let properties = Unmanaged<CFDictionary>.fromOpaque(first).takeUnretainedValue()
        let key = Unmanaged.passUnretained(kVTSampleAttachmentKey_QualityMetrics).toOpaque()
        guard let raw = CFDictionaryGetValue(properties, key) else { return nil }
        let values = Unmanaged<CFDictionary>.fromOpaque(raw).takeUnretainedValue()

        func mse(_ key: CFString) -> Double? {
            let name = Unmanaged.passUnretained(key).toOpaque()
            guard let pointer = CFDictionaryGetValue(values, name) else { return nil }
            let number = Unmanaged<CFTypeRef>.fromOpaque(pointer).takeUnretainedValue()
            guard CFGetTypeID(number) == CFNumberGetTypeID() else { return nil }
            var value = 0.0
            guard CFNumberGetValue(unsafeBitCast(number, to: CFNumber.self), .doubleType, &value),
                  value.isFinite, value >= 0 else { return nil }
            return value
        }

        guard let y = mse(kVTSampleAttachmentQualityMetricsKey_LumaMeanSquaredError),
              let u = mse(kVTSampleAttachmentQualityMetricsKey_ChromaBlueMeanSquaredError),
              let v = mse(kVTSampleAttachmentQualityMetricsKey_ChromaRedMeanSquaredError) else { return nil }
        return sqrt(max(y, u, v)) * 255 / peak
    }
}
