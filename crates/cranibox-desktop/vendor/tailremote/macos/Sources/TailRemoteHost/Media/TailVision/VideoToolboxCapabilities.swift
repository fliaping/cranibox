import CTailVision
import CoreVideo
import Foundation
import VideoToolbox

final class VideoToolboxCapabilities {
    private static let sdr = VideoToolboxCapabilities().probe(hdr: false)
    private static let hdr10 = VideoToolboxCapabilities().probe(hdr: true)

    static func supportsDynamicQuality(hdr: Bool) -> Bool {
        hdr ? hdr10 : sdr
    }

    private var lowBytes = 0
    private var highBytes = 0

    private static func texture(width: Int, type: OSType, attributes: CFDictionary) -> CVPixelBuffer? {
        var image: CVPixelBuffer?
        guard CVPixelBufferCreate(nil, width, width, type, attributes, &image) == noErr,
              let image, CVPixelBufferLockBaseAddress(image, []) == kCVReturnSuccess else { return nil }
        defer { CVPixelBufferUnlockBaseAddress(image, []) }
        let tenBit = type == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange
        for plane in 0...1 {
            guard let base = CVPixelBufferGetBaseAddressOfPlane(image, plane) else { return nil }
            let pitch = CVPixelBufferGetBytesPerRowOfPlane(image, plane)
            for y in 0..<(width >> plane) {
                let row = base + y * pitch
                for x in 0..<width {
                    let luma = 40 + ((17 * x + 31 * y + 19 * (x ^ y)) & 127)
                    let value = plane == 0 ? luma : 128
                    if tenBit {
                        row.storeBytes(of: UInt16(value << 8), toByteOffset: 2 * x, as: UInt16.self)
                    } else {
                        row.storeBytes(of: UInt8(value), toByteOffset: x, as: UInt8.self)
                    }
                }
            }
        }
        return image
    }

    private func probe(hdr: Bool) -> Bool {
        let width = 128
        let type = hdr ? kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange
        let attributes = [kCVPixelBufferPixelFormatTypeKey: type, kCVPixelBufferIOSurfacePropertiesKey: [:]] as CFDictionary
        guard let image = Self.texture(width: width, type: type, attributes: attributes) else { return false }
        var encoder: VTCompressionSession?
        let result = VTCompressionSessionCreate(
            allocator: nil, width: Int32(width), height: Int32(width), codecType: kCMVideoCodecType_HEVC,
            encoderSpecification: [kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder: true] as CFDictionary,
            imageBufferAttributes: attributes, compressedDataAllocator: nil,
            outputCallback: { context, frame, status, _, sample in
                guard status == noErr, let context, let sample else { return }
                let owner = Unmanaged<VideoToolboxCapabilities>.fromOpaque(context).takeUnretainedValue()
                if frame == nil { owner.lowBytes = CMSampleBufferGetTotalSampleSize(sample) }
                else { owner.highBytes = CMSampleBufferGetTotalSampleSize(sample) }
            },
            refcon: Unmanaged.passUnretained(self).toOpaque(), compressionSessionOut: &encoder
        )
        guard result == noErr, let encoder else { return false }
        defer { VTCompressionSessionInvalidate(encoder) }
        VTSessionSetProperty(encoder, key: kVTCompressionPropertyKey_RealTime, value: kCFBooleanFalse)
        VTSessionSetProperty(encoder, key: kVTCompressionPropertyKey_AllowFrameReordering, value: kCFBooleanFalse)
        let profile = hdr ? kVTProfileLevel_HEVC_Main10_AutoLevel : kVTProfileLevel_HEVC_Main_AutoLevel
        guard VTSessionSetProperty(encoder, key: kVTCompressionPropertyKey_ProfileLevel, value: profile) == noErr
        else { return false }
        let forceKey = [kVTEncodeFrameOptionKey_ForceKeyFrame: true] as CFDictionary
        for index in 0...1 {
            let quality = NSNumber(value: index == 0 ? 0.25 : 0.75)
            guard VTSessionSetProperty(encoder, key: kVTCompressionPropertyKey_Quality, value: quality) == noErr,
                  VTCompressionSessionEncodeFrame(
                      encoder, imageBuffer: image,
                      presentationTimeStamp: CMTime(value: Int64(index), timescale: 60),
                      duration: CMTime(value: 1, timescale: 60), frameProperties: forceKey,
                      sourceFrameRefcon: UnsafeMutableRawPointer(bitPattern: index), infoFlagsOut: nil
                  ) == noErr else { return false }
        }
        guard VTCompressionSessionCompleteFrames(encoder, untilPresentationTimeStamp: .invalid) == noErr
        else { return false }
        return tailvision_select_control(true, UInt32(clamping: lowBytes), UInt32(clamping: highBytes)) == TAILVISION_QUALITY
    }
}
