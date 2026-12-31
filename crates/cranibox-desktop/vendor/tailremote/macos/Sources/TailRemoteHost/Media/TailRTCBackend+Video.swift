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
    let sequence = UInt64(UInt(bitPattern: sourceFrameRefCon))
    let refconBits: UInt64
    if let engine = box.tailVision {
        guard let tag = engine.tag(for: sequence) else { return }
        refconBits = tag
    } else {
        refconBits = sequence
    }
    let wasForcedKeyFrame = (refconBits & 1) != 0
    let encodeStartUs = (refconBits >> 1) & 0x7FFF_FFFF
    let rtpTs90k = UInt32(truncatingIfNeeded: refconBits >> 32)
    if status == noErr, infoFlags.contains(.frameDropped) {
        box.tailVision?.failed(sequence)
        if wasForcedKeyFrame {
            session.armKeyFrameAfterDrop()
        }
        session.notifyFrameDropped()
        return
    }
    guard status == noErr, let sampleBuffer else {
        box.tailVision?.failed(sequence)
        session.armKeyFrame()
        return
    }
    let nowUs = (DispatchTime.now().uptimeNanoseconds / 1_000) & 0x7FFF_FFFF
    let deltaUs = (nowUs &- encodeStartUs) & 0x7FFF_FFFF
    let encodeDurationNs: UInt64 = (deltaUs < 60_000_000) ? deltaUs * 1_000 : 0
    session.handleEncodedSample(sampleBuffer, rtpTs90k: rtpTs90k, encodeDurationNs: encodeDurationNs,
                                tailVision: box.tailVision, sequence: sequence)
}

extension TailRTCSession {
    static let tailVisionEnabled = ProcessInfo.processInfo.environment["TAILREMOTE_TAILVISION"] != "0"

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
        let verified = verifiedClientLevel.flatMap { $0 >= CaptureLimits.minHEVCLevel ? $0 : nil }
        if let effectiveLevel = [sdpLevel, verified].compactMap({ $0 }).max() {
            let key = CaptureLimits.hevcLevels.keys.filter { $0 <= effectiveLevel }.max() ?? CaptureLimits.minHEVCLevel
            return CaptureLimits.hevcLevels[key]!
        }
        return CaptureLimits.hevcLevels[153]!
    }

    static func resolveH264ProfileAndLimits(_ profileID: String) -> (CFString, CaptureLimits) {
        let lower = profileID.lowercased()
        let levelHex = lower.count == 6 ? String(lower.suffix(2)) : "32"
        let levelIdc = Int(levelHex, radix: 16) ?? 0x32
        let matched = H264HighLevel.floorMatch(levelIdc)
        let limits = matched.captureLimits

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
            vtProfile = levelIdc > 0x34 ? kVTProfileLevel_H264_High_AutoLevel : matched.profile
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
        lowLatency: Bool,
        dataRateLimitBps: Int? = nil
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
            let capBps = stateLock.withLock { $0.maxBitrateCapBps }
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
            let limitBps = max(300_000, dataRateLimitBps ?? clamped)
            let bytesLimit = max(30_000, Int(Double(limitBps) / 8.0 * burstMultiplier * windowSec))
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
        let dropped = stateLock.withLock { state -> Bool in
            guard state.fixedBenchmarkBitrateBps == nil else { return false }
            let effectivePrev = min(state.targetBitrateBps, state.maxBitrateCapBps)
            let clamped = min(max(bps, 300_000), state.maxBitrateCapBps)
            state.targetBitrateBps = clamped
            state.pendingBitrateBps = clamped
            return tr_pacer_bitrate_dropped(Int64(effectivePrev), Int64(clamped))
        }
        if dropped {
            HTTPTransferPacer.shared.noteCongestion()
        }
    }

    private static let forceKeyFrameProps: CFDictionary = [
        kVTEncodeFrameOptionKey_ForceKeyFrame: kCFBooleanTrue!
    ] as CFDictionary

    private static func frameRateHint(_ fps: Int, _ width: Int32, _ height: Int32, lowLatency: Bool) -> NSNumber {
        if lowLatency {
            let blocks = ((Int(width) + 15) / 16) * ((Int(height) + 15) / 16)
            if blocks * fps > H264HighLevel.levels[0x34]!.maxBlocksPerSecond { return 12 }
        }
        return NSNumber(value: fps)
    }

    private func ensureEncoderLocked(
        width: Int32,
        height: Int32,
        color: MediaColor,
        dynamicQuality: Bool,
        limitChanged: inout Bool,
        preferSpeed: Bool = true
    ) -> (session: VTCompressionSession?, oldEncoder: OwnedVTEncoder?, lowLatency: Bool) {
        if let vtEncoder, vtWidth == width, vtHeight == height, vtColor == color,
           (!isHEVC || vtPrefersSpeed == preferSpeed) {
            return (vtEncoder.session, nil, vtEncoder.isLowLatencyRateControl)
        }
        videoEncoderGeneration &+= 1
        let oldEncoder = vtEncoder
        vtEncoder = nil
        vtWidth = 0
        vtHeight = 0
        vtColor = .standard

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
            kCVPixelBufferPixelFormatTypeKey: color.pixelFormat,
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

        if let streamBudget, streamBudget.dataSaver {
            limitChanged = setBitrateCap(streamBudget.limit(width: width, height: height, fps: targetFps))
        }
        let initExpectedFps = max(1, targetFps)
        let (initBps, initCapBps, initFixed) = stateLock.withLock {
            ($0.targetBitrateBps, $0.maxBitrateCapBps, $0.fixedBenchmarkBitrateBps != nil)
        }
        let coreProps: [(CFString, CFTypeRef)] = [
            (kVTCompressionPropertyKey_RealTime, adaptiveHEVC ? kCFBooleanFalse : kCFBooleanTrue),
            (kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse),
            (kVTCompressionPropertyKey_ProfileLevel, color == .hdr10 ? kVTProfileLevel_HEVC_Main10_AutoLevel : profileLevel),
            (kVTCompressionPropertyKey_ColorPrimaries, color.primaries),
            (kVTCompressionPropertyKey_TransferFunction, color.transfer),
            (kVTCompressionPropertyKey_YCbCrMatrix, color.matrix),
            (kVTCompressionPropertyKey_ExpectedFrameRate, Self.frameRateHint(initExpectedFps, width, height, lowLatency: lowLatencyRateControl)),
            (kVTCompressionPropertyKey_MaxKeyFrameInterval, NSNumber(value: 7200)),
            (kVTCompressionPropertyKey_MaxKeyFrameIntervalDuration, NSNumber(value: 240))
        ]
        for (key, value) in coreProps {
            _ = VTSessionSetProperty(created, key: key, value: value)
        }
        if adaptiveHEVC {
            encBox.tailVision = VideoToolboxTailVision(
                session: created, width: width, height: height, bitsPerSecond: initBps,
                fps: initExpectedFps, hdr: color == .hdr10, dynamicQuality: dynamicQuality
            )
        }
        if encBox.tailVision == nil {
            applyBitrateProperties(
                created,
                bps: initBps,
                isFixed: initFixed,
                lowLatency: lowLatencyRateControl,
                dataRateLimitBps: initFixed ? nil : max(initCapBps, 50_000_000)
            )
        }

        let maxDelayCount = (isHEVC && is4K) ? 1 : 0
        var optionalProps: [(CFString, CFTypeRef)] = [
            (kVTCompressionPropertyKey_MaxFrameDelayCount, NSNumber(value: maxDelayCount)),
            (kVTCompressionPropertyKey_PrioritizeEncodingSpeedOverQuality, (isHEVC && !preferSpeed) ? kCFBooleanFalse : kCFBooleanTrue)
        ]
        if #available(macOS 12.0, *) {
            optionalProps.append((kVTCompressionPropertyKey_MaxAllowedFrameQP, NSNumber(value: 51)))
        }
        for (key, value) in optionalProps {
            _ = VTSessionSetProperty(created, key: key, value: value)
        }

        if encBox.tailVision != nil {
            VideoToolboxTailVision.configureMotion(created, pixels: Int(width) * Int(height), fps: initExpectedFps)
        }
        if let rtc {
            tailrtc_set_burst_pacing(rtc, is4K && encBox.tailVision?.constantRate == true ? 1 : 0)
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
        vtColor = color
        vtPrefersSpeed = preferSpeed
        lastEncodeTimestampNs = 0
        lastVTPtsNs = 0
        appliedExpectedFps = initExpectedFps
        appliedSettleActive = false
        statsLock.withLock { stats in
            stats.width = Int(width)
            stats.height = Int(height)
        }
        return (created, oldEncoder, lowLatencyRateControl)
    }

    @discardableResult
    func advanceVideoEncoderGeneration() -> UInt64 {
        encodeLock.withLock {
            videoEncoderGeneration &+= 1
            return videoEncoderGeneration
        }
    }

    func prepareVideoEncoder(width: Int, height: Int, color: MediaColor, generation: UInt64) {
        let dynamicQuality = adaptiveHEVC && VideoToolboxCapabilities.supportsDynamicQuality(hdr: color == .hdr10)
        var limitChanged = false
        encodeLock.withLock {
            guard !isClosed, vtEncoder == nil, videoEncoderGeneration == generation else { return }
            _ = ensureEncoderLocked(width: Int32(width), height: Int32(height), color: color,
                                    dynamicQuality: dynamicQuality, limitChanged: &limitChanged)
        }
        if limitChanged { applyBitrateLimit() }
    }

    func setPostStopSettle(_ active: Bool) {
        encodeLock.withLock {
            isPostStopSettle = active
        }
    }

    private static func pixelColor(_ buffer: CVPixelBuffer) -> MediaColor {
        if CVPixelBufferGetPixelFormatType(buffer) == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange { return .hdr10 }
        guard let raw = CVBufferCopyAttachment(buffer, kCVImageBufferColorPrimariesKey, nil) else { return .standard }
        return CFEqual(raw, kCVImageBufferColorPrimaries_P3_D65) ? .displayP3 : .standard
    }

    static let hevcMaxPtsStepNs: Int64 = 500_000_000

    static func nextEncoderPtsNs(
        timestampNs: Int64,
        lastInputTimestampNs: Int64,
        lastEncoderPtsNs: Int64,
        minDeltaNs: Int64,
        isHEVC: Bool
    ) -> Int64 {
        guard isHEVC, lastEncoderPtsNs > 0 else {
            return timestampNs
        }
        let rawDeltaNs = (lastInputTimestampNs > 0 && timestampNs > lastInputTimestampNs)
            ? (timestampNs - lastInputTimestampNs)
            : minDeltaNs
        let clampedDeltaNs = min(max(rawDeltaNs, 1_000_000), hevcMaxPtsStepNs)
        return lastEncoderPtsNs &+ clampedDeltaNs
    }

    func pushVideoFrame(_ pixelBuffer: CVPixelBuffer, timestampNs: Int64, forceKeyFrame: Bool) -> Bool {
        let width = Int32(CVPixelBufferGetWidth(pixelBuffer))
        let height = Int32(CVPixelBufferGetHeight(pixelBuffer))
        guard width > 0, height > 0 else { return false }
        let frameColor = Self.pixelColor(pixelBuffer)
        let dynamicQuality = adaptiveHEVC && VideoToolboxCapabilities.supportsDynamicQuality(hdr: frameColor == .hdr10)
        var limitChanged = false

        var tailVision: VideoToolboxTailVision?
        var fps = 0
        var saverMotion = false
        var burstBps = 0
        let (session, oldEncoder, lowLatency, shouldForceKF, vtPtsNs, frameDurationNs, expectedFpsUpdate, settleActive): (VTCompressionSession?, OwnedVTEncoder?, Bool, Bool, Int64, Int64, Int?, Bool) = encodeLock.withLock {
            guard !isClosed else { return (nil, nil, false, false, 0, 0, nil, false) }
            var preferSpeed = vtPrefersSpeed
            if isHEVC && !adaptiveHEVC {
                if isPostStopSettle {
                    hevcMotionFrames = 0
                    if hevcLastMotionNs > 0, timestampNs - hevcLastMotionNs >= 150_000_000 {
                        preferSpeed = false
                    }
                } else {
                    let motionGapNs = max(Int64(50_000_000), Int64(2_000_000_000 / max(1, targetFps)))
                    let delta = timestampNs - hevcLastMotionNs
                    hevcMotionFrames = delta > 0 && delta <= motionGapNs ? min(3, hevcMotionFrames + 1) : 1
                    hevcLastMotionNs = timestampNs
                    if hevcMotionFrames >= 3 { preferSpeed = true }
                }
            }
            let modeChanged = isHEVC && vtEncoder != nil && vtPrefersSpeed != preferSpeed
            let (enc, old, isLL) = ensureEncoderLocked(
                width: width, height: height, color: frameColor, dynamicQuality: dynamicQuality,
                limitChanged: &limitChanged, preferSpeed: preferSpeed
            )
            let (kf, kfDropped, currentBps): (Bool, Bool, Int) = stateLock.withLock { state in
                let result = (old != nil && !modeChanged) || forceKeyFrame || state.pendingKeyFrame
                state.pendingKeyFrame = false
                return (result, state.keyFrameDropCount > 0, state.targetBitrateBps)
            }
            guard enc != nil else { return (nil, old, false, kf, 0, 0, nil, false) }

            tailVision = vtEncoder?.callbackBox.tailVision
            fps = max(1, targetFps)
            let settleMode = isPostStopSettle && !kf
            let minDeltaNs = Int64(1_000_000_000 / fps)
            let maxDeltaNs = settleMode ? max(minDeltaNs, 250_000_000) : minDeltaNs * 2
            let clampedDeltaNs: Int64
            if lastEncodeTimestampNs > 0 && timestampNs > lastEncodeTimestampNs {
                let deltaNs = timestampNs - lastEncodeTimestampNs
                saverMotion = streamBudget?.dataSaver == true && !isPostStopSettle && !kf && deltaNs <= 2 * minDeltaNs
                clampedDeltaNs = min(max(deltaNs, minDeltaNs), maxDeltaNs)
            } else {
                clampedDeltaNs = minDeltaNs
            }
            let nextPtsNs = Self.nextEncoderPtsNs(
                timestampNs: timestampNs,
                lastInputTimestampNs: lastEncodeTimestampNs,
                lastEncoderPtsNs: lastVTPtsNs,
                minDeltaNs: minDeltaNs,
                isHEVC: isHEVC
            )
            lastVTPtsNs = nextPtsNs
            if timestampNs > lastEncodeTimestampNs {
                lastEncodeTimestampNs = timestampNs
            }

            let is4K = Int(width) * Int(height) > 2560 * 1440
            if is4K, tailVision?.constantRate == true, let rtc {
                burstBps = Int(tailrtc_burst_delivery_bps(rtc))
            }
            let desiredExpectedFps: Int
            let settleActiveResult: Bool
            if tailVision != nil {
                desiredExpectedFps = fps
                settleActiveResult = isPostStopSettle
            } else if settleMode {
                let settleFps: Int?
                if is4K {
                    if currentBps < 1_500_000 { settleFps = 4 }
                    else if currentBps < 3_000_000 { settleFps = 5 }
                    else { settleFps = currentBps < 6_000_000 ? 6 : nil }
                } else {
                    if currentBps < 1_200_000 { settleFps = 3 }
                    else if currentBps < 2_000_000 { settleFps = 5 }
                    else { settleFps = currentBps < 4_000_000 ? 6 : nil }
                }
                if let settleFps {
                    desiredExpectedFps = min(fps, settleFps)
                } else {
                    desiredExpectedFps = fps
                }
                settleActiveResult = true
            } else if kf {
                if isPostStopSettle || kfDropped || currentBps < 1_500_000 {
                    desiredExpectedFps = min(fps, currentBps < 2_000_000 ? 6 : 12)
                    settleActiveResult = true
                } else {
                    desiredExpectedFps = fps
                    settleActiveResult = false
                }
            } else {
                desiredExpectedFps = fps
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
                stateLock.withLock { state in
                    if state.pendingBitrateBps == nil {
                        state.pendingBitrateBps = state.targetBitrateBps
                    }
                }
            }
            return (enc, old, isLL, kf, nextPtsNs, clampedDeltaNs, nextExpectedFps, settleActiveResult)
        }

        if limitChanged { applyBitrateLimit() }
        if let oldEncoder {
            if isHEVC {
                VTCompressionSessionCompleteFrames(oldEncoder.session, untilPresentationTimeStamp: .invalid)
            }
            oldEncoder.invalidateAndRelease()
        }
        guard let session else { return false }

        // Apply pending encoder property updates outside encodeLock.
        let (newBps, targetBps, capBps) = stateLock.withLock { state in
            let pending = state.pendingBitrateBps
            state.pendingBitrateBps = nil
            return (pending, state.targetBitrateBps, state.maxBitrateCapBps)
        }
        let rtpTs90k = timestampNs > 0
            ? UInt32(truncatingIfNeeded: (UInt64(bitPattern: timestampNs) &* 90) / 1_000_000)
            : 0
        let framePixels = Int(width) * Int(height)
        var submission: VideoToolboxTailVision.Submission?
        if let tailVision {
            let rate = saverMotion ? min(targetBps, max(300_000, min(3_000_000, capBps * 4 / 5))) : targetBps
            let limit = burstBps > 0 ? max(300_000, 2 * (burstBps - capBps), burstBps * 5 / fps) : 0
            guard let prepared = tailVision.prepare(
                session: session, image: pixelBuffer, bitsPerSecond: rate, rateLimit: limit, fps: fps,
                refresh: settleActive, keyframe: shouldForceKF, timestamp: rtpTs90k,
                sourceNs: UInt64(max(0, timestampNs))
            ) else { return false }
            submission = prepared
        } else if let newBps {
            applyBitrateProperties(session, bps: newBps, isSettle: settleActive, isKeyFrame: shouldForceKF, pixels: framePixels, lowLatency: lowLatency)
        }
        if let expectedFpsUpdate {
            _ = VTSessionSetProperty(
                session,
                key: kVTCompressionPropertyKey_ExpectedFrameRate,
                value: Self.frameRateHint(expectedFpsUpdate, width, height, lowLatency: lowLatency)
            )
        }

        let pts = CMTime(value: vtPtsNs, timescale: 1_000_000_000)
        let frameDuration = CMTime(value: frameDurationNs, timescale: 1_000_000_000)
        let encodeStartUs = (DispatchTime.now().uptimeNanoseconds / 1_000) & 0x7FFF_FFFF
        let refconBits = (UInt64(rtpTs90k) << 32) | (encodeStartUs << 1) | (shouldForceKF ? 1 : 0)
        let sequence: UInt64
        if let tailVision, let submission {
            guard tailVision.submit(submission, tag: refconBits) else { return false }
            sequence = submission.ticket.sequence
        } else {
            sequence = refconBits
        }
        let sourceRefcon = UnsafeMutableRawPointer(bitPattern: UInt(truncatingIfNeeded: sequence))
        let encStatus = VTCompressionSessionEncodeFrame(
            session,
            imageBuffer: pixelBuffer,
            presentationTimeStamp: pts,
            duration: frameDuration,
            frameProperties: shouldForceKF ? Self.forceKeyFrameProps : nil,
            sourceFrameRefcon: sourceRefcon,
            infoFlagsOut: nil
        )
        if encStatus != noErr { tailVision?.failed(sequence) }
        if encStatus != noErr && shouldForceKF {
            armKeyFrame()
        }
        return encStatus == noErr
    }

    fileprivate func handleEncodedSample(
        _ sample: CMSampleBuffer, rtpTs90k: UInt32, encodeDurationNs: UInt64,
        tailVision: VideoToolboxTailVision?, sequence: UInt64
    ) {
        guard let block = CMSampleBufferGetDataBuffer(sample),
              let format = CMSampleBufferGetFormatDescription(sample) else {
            tailVision?.failed(sequence)
            return
        }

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
            guard totalLen > 0 else {
                tailVision?.failed(sequence)
                return
            }
        }

        let isHDRKeyframe = sampleIsHEVC && isKeyframe && CMFormatDescriptionGetExtension(
            format, extensionKey: kCMFormatDescriptionExtension_TransferFunction
        ).map { CFEqual($0, MediaColor.hdr10.transfer) } == true
        let nowNs = DispatchTime.now().uptimeNanoseconds
        let payload = sampleIsHEVC && tailVision?.constantRate == true
            ? VideoToolboxTailVision.payloadSize(block, bytes: totalLen) : totalLen
        let sentOK: Bool = packetizeLock.withLock {
            guard let activeRTC = self.packetizeRTC else { return false }
            var frame = tailrtc_video_frame_t()
            frame.codec = sampleIsHEVC ? TAILRTC_CODEC_H265 : TAILRTC_CODEC_H264
            frame.len = payload
            frame.is_avcc = 1
            frame.rtp_timestamp_90khz = rtpTs90k
            frame.is_keyframe = isKeyframe ? 1 : 0
            frame.vps = vpsPtr
            frame.vps_len = vpsLen
            frame.sps = spsPtr
            frame.sps_len = spsLen
            frame.pps = ppsPtr
            frame.pps_len = ppsLen

            func send(_ data: UnsafePointer<UInt8>?) -> Int32 {
                frame.data = data
                guard isHDRKeyframe else { return tailrtc_send_video_frame_ex(activeRTC, &frame) }
                return MediaColor.hdr10PrefixSEI.withUnsafeBufferPointer { sei in
                    frame.prefix_sei = sei.baseAddress
                    frame.prefix_sei_len = sei.count
                    return tailrtc_send_video_frame_ex(activeRTC, &frame)
                }
            }

            let sendRc: Int32
            if isContiguous, let dataPtr {
                sendRc = dataPtr.withMemoryRebound(to: UInt8.self, capacity: totalLen) { u8Ptr in
                    send(UnsafePointer(u8Ptr))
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
                sendRc = contiguousScratch.withUnsafeBufferPointer { send($0.baseAddress) }
            }
            if sendRc == 0 {
                stateLock.withLock { $0.pendingKeyFrame = true }
                return false
            }
            if sendRc < 0 {
                return false
            }
            return true
        }
        if sampleIsHEVC {
            let bytes = payload + vpsLen + spsLen + ppsLen + (isHDRKeyframe ? MediaColor.hdr10PrefixSEI.count : 0)
            tailVision?.observe(bytes: bytes, sent: sentOK, sample: sample,
                                timeNs: nowNs, sequence: sequence)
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
