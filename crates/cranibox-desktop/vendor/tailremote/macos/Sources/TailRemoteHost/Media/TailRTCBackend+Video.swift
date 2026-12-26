import CoreMedia
import CoreVideo
import CTailRTC
import Foundation
import VideoToolbox

private func tailrtcVTOutputCallback(
    outputCallbackRefCon: UnsafeMutableRawPointer?,
    sourceFrameRefCon: UnsafeMutableRawPointer?,
    status: OSStatus,
    infoFlags: VTEncodeInfoFlags,
    sampleBuffer: CMSampleBuffer?
) {
    guard let outputCallbackRefCon else { return }
    let box = Unmanaged<TailRTCCallbackBox>.fromOpaque(outputCallbackRefCon).takeUnretainedValue()
    guard let session = box.session else { return }
    let refconBits = UInt64(UInt(bitPattern: sourceFrameRefCon))
    let wasForcedKeyFrame = (refconBits & 1) != 0
    let encodeStartUs = refconBits >> 1
    if status == noErr, infoFlags.contains(.frameDropped) {
        if wasForcedKeyFrame {
            session.armKeyFrameAfterDrop()
        }
        session.notifyFrameDropped()
        return
    }
    guard status == noErr, let sampleBuffer else {
        session.armKeyFrame()
        return
    }
    let nowUs = DispatchTime.now().uptimeNanoseconds / 1_000
    let encodeDurationNs: UInt64 = (encodeStartUs > 0 && nowUs >= encodeStartUs)
        ? (nowUs - encodeStartUs) * 1_000
        : 0
    let pts = CMSampleBufferGetPresentationTimeStamp(sampleBuffer)
    let rtpTs90k: UInt32
    if pts.isValid && pts.timescale > 0 {
        if pts.timescale == 1_000_000_000 {
            rtpTs90k = UInt32(truncatingIfNeeded: (UInt64(bitPattern: pts.value) &* 90) / 1_000_000)
        } else {
            let scaled = CMTimeConvertScale(pts, timescale: 90_000, method: .default)
            rtpTs90k = UInt32(truncatingIfNeeded: scaled.value)
        }
    } else {
        rtpTs90k = 0
    }
    session.handleEncodedSample(sampleBuffer, rtpTs90k: rtpTs90k, encodeDurationNs: encodeDurationNs)
}

extension TailRTCSession {
    static func resolveHEVCLimits(fmtp: String, verifiedClientLevel: Int? = nil) -> CaptureLimits {
        var levelId: Int?
        var maxRecvLevelId: Int?
        for part in fmtp.split(separator: ";") {
            let kv = part.trimmingCharacters(in: .whitespaces).split(separator: "=", maxSplits: 1)
            guard kv.count == 2,
                  let val = Int(kv[1].trimmingCharacters(in: .whitespaces)) else { continue }
            switch kv[0].trimmingCharacters(in: .whitespaces).lowercased() {
            case "max-recv-level-id": maxRecvLevelId = val
            case "level-id": levelId = val
            default: break
            }
        }
        let sdpLevel = maxRecvLevelId ?? levelId
        let verified = verifiedClientLevel.flatMap { CaptureLimits.hevcLevels.keys.contains($0) ? $0 : nil }
        if let effectiveLevel = [sdpLevel, verified].compactMap({ $0 }).max() {
            let key = CaptureLimits.hevcLevels.keys.filter { $0 <= effectiveLevel }.max() ?? CaptureLimits.hevcLevels.keys.min()!
            return CaptureLimits.hevcLevels[key]!
        }
        return CaptureLimits.hevcLevels[153]!
    }

    static func resolveH264ProfileAndLimits(_ profileID: String) -> (CFString, CaptureLimits) {
        let lower = profileID.lowercased()
        let levelHex = lower.count == 6 ? String(lower.suffix(2)) : "32"
        let limits = (H264HighLevel.formats["6400" + levelHex] ?? H264HighLevel.formats["640032"]!).captureLimits

        let profileIdc = lower.count == 6 ? String(lower.prefix(2)) : "64"
        let vtProfile: CFString
        switch profileIdc {
        case "42":
            switch levelHex {
            case "1e": vtProfile = kVTProfileLevel_H264_Baseline_3_0
            case "1f": vtProfile = kVTProfileLevel_H264_Baseline_3_1
            case "20": vtProfile = kVTProfileLevel_H264_Baseline_3_2
            case "28": vtProfile = kVTProfileLevel_H264_Baseline_4_0
            case "29": vtProfile = kVTProfileLevel_H264_Baseline_4_1
            case "2a": vtProfile = kVTProfileLevel_H264_Baseline_4_2
            case "32": vtProfile = kVTProfileLevel_H264_Baseline_5_0
            case "33": vtProfile = kVTProfileLevel_H264_Baseline_5_1
            case "34": vtProfile = kVTProfileLevel_H264_Baseline_5_2
            default:   vtProfile = kVTProfileLevel_H264_Baseline_AutoLevel
            }
        case "4d":
            switch levelHex {
            case "1e": vtProfile = kVTProfileLevel_H264_Main_3_0
            case "1f": vtProfile = kVTProfileLevel_H264_Main_3_1
            case "20": vtProfile = kVTProfileLevel_H264_Main_3_2
            case "28": vtProfile = kVTProfileLevel_H264_Main_4_0
            case "29": vtProfile = kVTProfileLevel_H264_Main_4_1
            case "2a": vtProfile = kVTProfileLevel_H264_Main_4_2
            case "32": vtProfile = kVTProfileLevel_H264_Main_5_0
            case "33": vtProfile = kVTProfileLevel_H264_Main_5_1
            case "34": vtProfile = kVTProfileLevel_H264_Main_5_2
            default:   vtProfile = kVTProfileLevel_H264_Main_AutoLevel
            }
        case "64":
            vtProfile = (H264HighLevel.formats["6400" + levelHex] ?? H264HighLevel.formats["640032"]!).profile
        default:
            vtProfile = kVTProfileLevel_H264_Baseline_AutoLevel
        }
        return (vtProfile, limits)
    }

    private func applyBitrateProperties(
        _ vtSession: VTCompressionSession,
        bps: Int,
        isFixed: Bool = false,
        isSettle: Bool = false,
        isKeyFrame: Bool = false,
        pixels: Int = 0,
        lowLatency: Bool
    ) {
        let effectiveBps: Int
        if isFixed {
            effectiveBps = bps
        } else if isSettle && !isKeyFrame {
            let floorBps: Int
            if pixels > 2560 * 1440 {
                floorBps = 5_000_000
            } else if pixels > 1920 * 1080 {
                floorBps = 3_500_000
            } else {
                floorBps = 2_500_000
            }
            let capBps = bitrateLock.withLock { maxBitrateCapBps }
            effectiveBps = min(capBps, max(bps, floorBps))
        } else if isSettle {
            effectiveBps = bps
        } else {
            effectiveBps = Int(Double(bps) * 0.80)
        }
        let clamped = max(300_000, effectiveBps)
        _ = VTSessionSetProperty(
            vtSession,
            key: kVTCompressionPropertyKey_AverageBitRate,
            value: NSNumber(value: clamped)
        )
        if !lowLatency {
            let windowSec = 0.5
            let burstMultiplier = isSettle ? 2.0 : 1.50
            let bytesLimit = max(30_000, Int(Double(clamped) / 8.0 * burstMultiplier * windowSec))
            let dataRateLimits: [NSNumber] = [NSNumber(value: bytesLimit), NSNumber(value: windowSec)]
            _ = VTSessionSetProperty(
                vtSession,
                key: kVTCompressionPropertyKey_DataRateLimits,
                value: dataRateLimits as CFArray
            )
        }
    }

    func enqueueTargetBitrate(_ bps: Int) {
        guard bps > 0 else { return }
        let dropped = bitrateLock.withLock { () -> Bool in
            guard fixedBenchmarkBitrateBps == nil else { return false }
            let effectivePrev = min(targetBitrateBps, maxBitrateCapBps)
            let clamped = min(max(bps, 300_000), maxBitrateCapBps)
            targetBitrateBps = clamped
            pendingBitrateBps = clamped
            return tr_pacer_bitrate_dropped(Int64(effectivePrev), Int64(clamped))
        }
        if dropped {
            HTTPTransferPacer.shared.noteCongestion()
        }
    }

    private static let forceKeyFrameProps: CFDictionary = [
        kVTEncodeFrameOptionKey_ForceKeyFrame: kCFBooleanTrue!
    ] as CFDictionary

    private func ensureEncoderLocked(
        width: Int32,
        height: Int32
    ) -> (session: VTCompressionSession?, oldEncoder: OwnedVTEncoder?, lowLatency: Bool) {
        if let vtEncoder, vtWidth == width, vtHeight == height {
            return (vtEncoder.session, nil, vtEncoder.isLowLatencyRateControl)
        }
        let oldEncoder = vtEncoder
        vtEncoder = nil
        vtWidth = 0
        vtHeight = 0

        let codecType: CMVideoCodecType = isHEVC ? kCMVideoCodecType_HEVC : kCMVideoCodecType_H264
        let is4K = Int(width) * Int(height) > 2560 * 1440
        let useLowLatencyRateControl = !isHEVC
        let lowLatencySpec: [CFString: Any] = [
            kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder: true,
            kVTVideoEncoderSpecification_EnableLowLatencyRateControl: true
        ]
        let fallbackSpec: [CFString: Any] = [
            kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder: true
        ]
        let attrs: [CFString: Any] = [
            kCVPixelBufferPixelFormatTypeKey: kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
            kCVPixelBufferIOSurfacePropertiesKey: [:]
        ]

        let encBox = TailRTCCallbackBox(session: self)
        let encBoxRef = Unmanaged.passRetained(encBox)
        let refcon = encBoxRef.toOpaque()
        var newSession: VTCompressionSession?
        var lowLatencyRateControl = useLowLatencyRateControl
        var status: OSStatus = -1
        if useLowLatencyRateControl {
            status = VTCompressionSessionCreate(
                allocator: nil,
                width: width,
                height: height,
                codecType: codecType,
                encoderSpecification: lowLatencySpec as CFDictionary,
                imageBufferAttributes: attrs as CFDictionary,
                compressedDataAllocator: nil,
                outputCallback: tailrtcVTOutputCallback,
                refcon: refcon,
                compressionSessionOut: &newSession
            )
        }
        if status != noErr || newSession == nil {
            lowLatencyRateControl = false
            newSession = nil
            status = VTCompressionSessionCreate(
                allocator: nil,
                width: width,
                height: height,
                codecType: codecType,
                encoderSpecification: fallbackSpec as CFDictionary,
                imageBufferAttributes: attrs as CFDictionary,
                compressedDataAllocator: nil,
                outputCallback: tailrtcVTOutputCallback,
                refcon: refcon,
                compressionSessionOut: &newSession
            )
        }
        if (status != noErr || newSession == nil),
           ProcessInfo.processInfo.environment["TAILREMOTE_ALLOW_SW_ENCODER"] == "1" {
            newSession = nil
            status = VTCompressionSessionCreate(
                allocator: nil,
                width: width,
                height: height,
                codecType: codecType,
                encoderSpecification: nil,
                imageBufferAttributes: attrs as CFDictionary,
                compressedDataAllocator: nil,
                outputCallback: tailrtcVTOutputCallback,
                refcon: refcon,
                compressionSessionOut: &newSession
            )
        }
        guard status == noErr, let created = newSession else {
            encBox.detach()
            encBoxRef.release()
            return (nil, oldEncoder, false)
        }

        let initExpectedFps = max(1, targetFps)
        let coreProps: [(CFString, CFTypeRef)] = [
            (kVTCompressionPropertyKey_RealTime, kCFBooleanTrue),
            (kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse),
            (kVTCompressionPropertyKey_ProfileLevel, profileLevel),
            (kVTCompressionPropertyKey_ColorPrimaries, kCVImageBufferColorPrimaries_ITU_R_709_2),
            (kVTCompressionPropertyKey_TransferFunction, kCVImageBufferTransferFunction_ITU_R_709_2),
            (kVTCompressionPropertyKey_YCbCrMatrix, kCVImageBufferYCbCrMatrix_ITU_R_709_2),
            (kVTCompressionPropertyKey_ExpectedFrameRate, NSNumber(value: initExpectedFps)),
            (kVTCompressionPropertyKey_MaxKeyFrameInterval, NSNumber(value: 7200)),
            (kVTCompressionPropertyKey_MaxKeyFrameIntervalDuration, NSNumber(value: 240))
        ]
        for (key, value) in coreProps {
            _ = VTSessionSetProperty(created, key: key, value: value)
        }
        let (initBps, initFixed) = bitrateLock.withLock { (targetBitrateBps, fixedBenchmarkBitrateBps != nil) }
        applyBitrateProperties(created, bps: initBps, isFixed: initFixed, lowLatency: lowLatencyRateControl)

        let maxDelayCount = (isHEVC && is4K) ? 1 : 0
        var optionalProps: [(CFString, CFTypeRef)] = [
            (kVTCompressionPropertyKey_MaxFrameDelayCount, NSNumber(value: maxDelayCount)),
            (kVTCompressionPropertyKey_PrioritizeEncodingSpeedOverQuality, kCFBooleanTrue)
        ]
        if #available(macOS 12.0, *) {
            optionalProps.append((kVTCompressionPropertyKey_MaxAllowedFrameQP, NSNumber(value: 51)))
        }
        for (key, value) in optionalProps {
            _ = VTSessionSetProperty(created, key: key, value: value)
        }

        VTCompressionSessionPrepareToEncodeFrames(created)

        vtEncoder = OwnedVTEncoder(
            session: created,
            callbackBox: encBox,
            callbackBoxRef: encBoxRef,
            isLowLatencyRateControl: lowLatencyRateControl
        )
        vtWidth = width
        vtHeight = height
        lastEncodeTimestampNs = 0
        appliedExpectedFps = initExpectedFps
        appliedSettleActive = false
        statsLock.withLock { stats in
            stats.width = Int(width)
            stats.height = Int(height)
        }
        return (created, oldEncoder, lowLatencyRateControl)
    }

    func setPostStopSettle(_ active: Bool) {
        encodeLock.withLock {
            isPostStopSettle = active
        }
    }

    func pushVideoFrame(_ pixelBuffer: CVPixelBuffer, timestampNs: Int64, forceKeyFrame: Bool) {
        let width = Int32(CVPixelBufferGetWidth(pixelBuffer))
        let height = Int32(CVPixelBufferGetHeight(pixelBuffer))
        guard width > 0, height > 0 else { return }

        let (session, oldEncoder, lowLatency, shouldForceKF, frameDurationNs, expectedFpsUpdate, settleActive): (VTCompressionSession?, OwnedVTEncoder?, Bool, Bool, Int64, Int?, Bool) = encodeLock.withLock {
            guard !isClosed else { return (nil, nil, false, false, 0, nil, false) }
            let (enc, old, isLL) = ensureEncoderLocked(width: width, height: height)
            let (kf, kfDropped): (Bool, Bool) = keyFrameLock.withLock {
                let result = forceKeyFrame || pendingKeyFrame
                pendingKeyFrame = false
                return (result, keyFrameDropCount > 0)
            }
            guard enc != nil else { return (nil, old, false, kf, 0, nil, false) }

            let settleMode = isPostStopSettle && !kf
            let encFps = max(1, targetFps)
            let minDeltaNs = Int64(1_000_000_000 / encFps)
            let maxDeltaNs = settleMode ? max(minDeltaNs, 250_000_000) : minDeltaNs * 2
            let clampedDeltaNs: Int64
            if lastEncodeTimestampNs > 0 && timestampNs > lastEncodeTimestampNs {
                let deltaNs = timestampNs - lastEncodeTimestampNs
                clampedDeltaNs = min(max(deltaNs, minDeltaNs), maxDeltaNs)
            } else {
                clampedDeltaNs = minDeltaNs
            }
            if timestampNs > lastEncodeTimestampNs {
                lastEncodeTimestampNs = timestampNs
            }

            let is4K = Int(width) * Int(height) > 2560 * 1440
            let desiredExpectedFps: Int
            let settleActiveResult: Bool
            if settleMode {
                let settleFps: Int? = bitrateLock.withLock {
                    let bps = targetBitrateBps
                    if is4K {
                        if bps < 1_500_000 { return 4 }
                        if bps < 3_000_000 { return 5 }
                        return bps < 6_000_000 ? 6 : nil
                    }
                    if bps < 1_200_000 { return 3 }
                    if bps < 2_000_000 { return 5 }
                    return bps < 4_000_000 ? 6 : nil
                }
                if let settleFps {
                    desiredExpectedFps = min(encFps, settleFps)
                } else {
                    desiredExpectedFps = encFps
                }
                settleActiveResult = true
            } else if kf {
                let currentBps = bitrateLock.withLock { targetBitrateBps }
                if isPostStopSettle || kfDropped || currentBps < 1_500_000 {
                    desiredExpectedFps = min(encFps, currentBps < 2_000_000 ? 6 : 12)
                    settleActiveResult = true
                } else {
                    desiredExpectedFps = encFps
                    settleActiveResult = false
                }
            } else {
                desiredExpectedFps = encFps
                settleActiveResult = false
            }
            let nextExpectedFps: Int?
            if desiredExpectedFps != appliedExpectedFps {
                appliedExpectedFps = desiredExpectedFps
                nextExpectedFps = desiredExpectedFps
            } else {
                nextExpectedFps = nil
            }
            if nextExpectedFps != nil || settleActiveResult != appliedSettleActive {
                appliedSettleActive = settleActiveResult
                bitrateLock.withLock {
                    if pendingBitrateBps == nil {
                        pendingBitrateBps = targetBitrateBps
                    }
                }
            }
            return (enc, old, isLL, kf, clampedDeltaNs, nextExpectedFps, settleActiveResult)
        }

        if let oldEncoder {
            oldEncoder.invalidateAndRelease()
        }
        guard let session else { return }

        // Apply pending encoder property updates outside encodeLock.
        let newBps: Int? = bitrateLock.withLock {
            let b = pendingBitrateBps
            pendingBitrateBps = nil
            return b
        }
        let framePixels = Int(width) * Int(height)
        if let newBps {
            applyBitrateProperties(session, bps: newBps, isSettle: settleActive, isKeyFrame: shouldForceKF, pixels: framePixels, lowLatency: lowLatency)
        }
        if let expectedFpsUpdate {
            _ = VTSessionSetProperty(
                session,
                key: kVTCompressionPropertyKey_ExpectedFrameRate,
                value: NSNumber(value: expectedFpsUpdate)
            )
        }

        let pts = CMTime(value: timestampNs, timescale: 1_000_000_000)
        let frameDuration = CMTime(value: frameDurationNs, timescale: 1_000_000_000)
        let encodeStartUs = DispatchTime.now().uptimeNanoseconds / 1_000
        let refconBits = (encodeStartUs << 1) | (shouldForceKF ? 1 : 0)
        let sourceRefcon = UnsafeMutableRawPointer(bitPattern: UInt(truncatingIfNeeded: refconBits))
        let encStatus = VTCompressionSessionEncodeFrame(
            session,
            imageBuffer: pixelBuffer,
            presentationTimeStamp: pts,
            duration: frameDuration,
            frameProperties: shouldForceKF ? Self.forceKeyFrameProps : nil,
            sourceFrameRefcon: sourceRefcon,
            infoFlagsOut: nil
        )
        if encStatus != noErr && shouldForceKF {
            armKeyFrame()
        }
    }

    fileprivate func handleEncodedSample(_ sample: CMSampleBuffer, rtpTs90k: UInt32, encodeDurationNs: UInt64) {
        guard let block = CMSampleBufferGetDataBuffer(sample),
              let format = CMSampleBufferGetFormatDescription(sample) else { return }

        let isKeyframe: Bool = {
            guard let attachments = CMSampleBufferGetSampleAttachmentsArray(sample, createIfNecessary: false),
                  CFArrayGetCount(attachments) > 0,
                  let dictPtr = CFArrayGetValueAtIndex(attachments, 0) else {
                return true
            }
            let dict = Unmanaged<CFDictionary>.fromOpaque(dictPtr).takeUnretainedValue()
            let keyPtr = Unmanaged.passUnretained(kCMSampleAttachmentKey_NotSync).toOpaque()
            guard let valPtr = CFDictionaryGetValue(dict, keyPtr) else {
                return true
            }
            let cfBool = Unmanaged<CFBoolean>.fromOpaque(valPtr).takeUnretainedValue()
            return !CFBooleanGetValue(cfBool)
        }()

        let sampleIsHEVC = CMFormatDescriptionGetMediaSubType(format) == kCMVideoCodecType_HEVC

        var vpsPtr: UnsafePointer<UInt8>? = nil
        var vpsLen: Int = 0
        var spsPtr: UnsafePointer<UInt8>? = nil
        var spsLen: Int = 0
        var ppsPtr: UnsafePointer<UInt8>? = nil
        var ppsLen: Int = 0

        if isKeyframe {
            if sampleIsHEVC {
                var paramCount: Int = 0
                _ = CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(
                    format, parameterSetIndex: 0,
                    parameterSetPointerOut: nil, parameterSetSizeOut: nil,
                    parameterSetCountOut: &paramCount, nalUnitHeaderLengthOut: nil
                )
                for idx in 0..<min(paramCount, 8) {
                    var p: UnsafePointer<UInt8>? = nil
                    var l: Int = 0
                    if CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(
                        format, parameterSetIndex: idx,
                        parameterSetPointerOut: &p, parameterSetSizeOut: &l,
                        parameterSetCountOut: nil, nalUnitHeaderLengthOut: nil
                    ) == noErr, let p, l >= 2 {
                        let nalType = (p[0] >> 1) & 0x3F
                        if nalType == 32 && vpsPtr == nil {
                            vpsPtr = p; vpsLen = l
                        } else if nalType == 33 && spsPtr == nil {
                            spsPtr = p; spsLen = l
                        } else if nalType == 34 && ppsPtr == nil {
                            ppsPtr = p; ppsLen = l
                        }
                    }
                }
            } else {
                _ = CMVideoFormatDescriptionGetH264ParameterSetAtIndex(
                    format, parameterSetIndex: 0,
                    parameterSetPointerOut: &spsPtr, parameterSetSizeOut: &spsLen,
                    parameterSetCountOut: nil, nalUnitHeaderLengthOut: nil
                )
                _ = CMVideoFormatDescriptionGetH264ParameterSetAtIndex(
                    format, parameterSetIndex: 1,
                    parameterSetPointerOut: &ppsPtr, parameterSetSizeOut: &ppsLen,
                    parameterSetCountOut: nil, nalUnitHeaderLengthOut: nil
                )
            }
        }

        var lengthAtOffset: Int = 0
        var totalLen: Int = 0
        var dataPtr: UnsafeMutablePointer<CChar>? = nil
        let ptrStatus = CMBlockBufferGetDataPointer(
            block,
            atOffset: 0,
            lengthAtOffsetOut: &lengthAtOffset,
            totalLengthOut: &totalLen,
            dataPointerOut: &dataPtr
        )
        let isContiguous = (ptrStatus == kCMBlockBufferNoErr && dataPtr != nil && lengthAtOffset == totalLen && totalLen > 0)
        if !isContiguous {
            totalLen = CMBlockBufferGetDataLength(block)
            guard totalLen > 0 else { return }
        }

        let nowNs = DispatchTime.now().uptimeNanoseconds
        let sentOK: Bool = packetizeLock.withLock {
            guard let activeRTC = self.packetizeRTC else { return false }
            var frame = tailrtc_video_frame_t()
            frame.codec = sampleIsHEVC ? TAILRTC_CODEC_H265 : TAILRTC_CODEC_H264
            frame.len = totalLen
            frame.is_avcc = 1
            frame.rtp_timestamp_90khz = rtpTs90k
            frame.is_keyframe = isKeyframe ? 1 : 0
            frame.vps = vpsPtr
            frame.vps_len = vpsLen
            frame.sps = spsPtr
            frame.sps_len = spsLen
            frame.pps = ppsPtr
            frame.pps_len = ppsLen

            let sendRc: Int32
            if isContiguous, let dataPtr {
                sendRc = dataPtr.withMemoryRebound(to: UInt8.self, capacity: totalLen) { u8Ptr in
                    frame.data = UnsafePointer(u8Ptr)
                    return tailrtc_send_video_frame_ex(activeRTC, &frame)
                }
            } else {
                if contiguousScratch.count < totalLen {
                    contiguousScratch = [UInt8](repeating: 0, count: totalLen)
                }
                let copyStatus = contiguousScratch.withUnsafeMutableBytes { dst in
                    CMBlockBufferCopyDataBytes(
                        block,
                        atOffset: 0,
                        dataLength: totalLen,
                        destination: dst.baseAddress!
                    )
                }
                guard copyStatus == kCMBlockBufferNoErr else { return false }
                sendRc = contiguousScratch.withUnsafeBufferPointer { buf in
                    frame.data = buf.baseAddress
                    return tailrtc_send_video_frame_ex(activeRTC, &frame)
                }
            }
            if sendRc <= 0 {
                keyFrameLock.withLock {
                    pendingKeyFrame = true
                }
                return false
            }
            return true
        }
        if sentOK {
            if isKeyframe {
                clearKeyFrameDropCount()
            }
            statsLock.withLock { stats in
                if stats.firstFrameUptimeNs == 0 {
                    stats.firstFrameUptimeNs = nowNs
                }
                stats.lastFrameUptimeNs = nowNs
                stats.totalEncodeNs &+= encodeDurationNs
                stats.framesEncoded += 1
            }
        }
    }
}
