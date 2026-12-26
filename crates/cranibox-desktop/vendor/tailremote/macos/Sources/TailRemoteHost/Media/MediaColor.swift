import AppKit
import ScreenCaptureKit
import VideoToolbox

enum MediaColor: Equatable {
    case standard, displayP3, hdr10

    var pixelFormat: OSType {
        self == .hdr10 ? kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange
            : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange
    }
    var colorSpace: CFString {
        switch self {
        case .standard: return CGColorSpace.sRGB
        case .displayP3: return CGColorSpace.displayP3
        case .hdr10: return CGColorSpace.itur_2100_PQ
        }
    }
    var primaries: CFString {
        switch self {
        case .standard: return kCVImageBufferColorPrimaries_ITU_R_709_2
        case .displayP3: return kCVImageBufferColorPrimaries_P3_D65
        case .hdr10: return kCVImageBufferColorPrimaries_ITU_R_2020
        }
    }
    var transfer: CFString {
        self == .hdr10 ? kCVImageBufferTransferFunction_SMPTE_ST_2084_PQ
            : kCVImageBufferTransferFunction_sRGB
    }
    var matrix: CFString {
        self == .hdr10 ? kCVImageBufferYCbCrMatrix_ITU_R_2020
            : kCVImageBufferYCbCrMatrix_ITU_R_709_2
    }

    @HostActor
    static func supportsHDR(_ displayID: CGDirectDisplayID) -> Bool {
        #if arch(arm64)
        if #available(macOS 15.0, *) {
            return NSScreen.screens.first {
                ($0.deviceDescription[NSDeviceDescriptionKey("NSScreenNumber")] as? NSNumber)?.uint32Value == displayID
            }.map { $0.maximumPotentialExtendedDynamicRangeColorComponentValue > 1 } ?? false
        }
        #endif
        return false
    }

    @HostActor
    static func capture(displayID: CGDirectDisplayID, hdr: Bool) -> MediaColor {
        if hdr && supportsHDR(displayID) { return .hdr10 }
        return CGDisplayCopyColorSpace(displayID).isWideGamutRGB ? .displayP3 : .standard
    }

    init(configuration: SCStreamConfiguration) {
        self = configuration.pixelFormat == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange
            ? .hdr10 : (configuration.colorSpaceName == CGColorSpace.displayP3 ? .displayP3 : .standard)
    }

    func apply(to config: SCStreamConfiguration) {
        if #available(macOS 15.0, *) {
            config.captureDynamicRange = self == .hdr10 ? .hdrCanonicalDisplay : .SDR
        }
        config.pixelFormat = pixelFormat
        config.colorSpaceName = colorSpace
        config.colorMatrix = matrix
    }

    func tag(_ buffer: CVPixelBuffer) {
        CVBufferSetAttachment(buffer, kCVImageBufferColorPrimariesKey, primaries, .shouldPropagate)
        CVBufferSetAttachment(buffer, kCVImageBufferTransferFunctionKey, transfer, .shouldPropagate)
        CVBufferSetAttachment(buffer, kCVImageBufferYCbCrMatrixKey, matrix, .shouldPropagate)
    }
}
