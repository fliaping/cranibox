import CoreMedia
import ScreenCaptureKit
import VideoToolbox

struct MediaError: LocalizedError {
    let errorDescription: String?
    init(_ message: String) { errorDescription = message }
}

// H.264 counts 16x16 macroblocks; HEVC counts luma samples.
struct CaptureLimits {
    let blockSize: Int
    let maxBlocksPerFrame: Int
    let maxBlocksPerSecond: Int

    static let hevcLevels: [Int: CaptureLimits] = [
        90: .init(blockSize: 1, maxBlocksPerFrame: 552960, maxBlocksPerSecond: 16588800),
        93: .init(blockSize: 1, maxBlocksPerFrame: 983040, maxBlocksPerSecond: 33177600),
        120: .init(blockSize: 1, maxBlocksPerFrame: 2228224, maxBlocksPerSecond: 66846720),
        123: .init(blockSize: 1, maxBlocksPerFrame: 2228224, maxBlocksPerSecond: 133693440),
        150: .init(blockSize: 1, maxBlocksPerFrame: 8912896, maxBlocksPerSecond: 267386880),
        153: .init(blockSize: 1, maxBlocksPerFrame: 8912896, maxBlocksPerSecond: 534773760),
        156: .init(blockSize: 1, maxBlocksPerFrame: 8912896, maxBlocksPerSecond: 1069547520),
        180: .init(blockSize: 1, maxBlocksPerFrame: 35651584, maxBlocksPerSecond: 1069547520),
        183: .init(blockSize: 1, maxBlocksPerFrame: 35651584, maxBlocksPerSecond: 2139095040),
        186: .init(blockSize: 1, maxBlocksPerFrame: 35651584, maxBlocksPerSecond: 4278190080)
    ]

    static let minHEVCLevel: Int = hevcLevels.keys.min()!
}

// Maximum macroblocks per picture and per second from H.264 Table A-1.
struct H264HighLevel {
    let profile: CFString
    let maxBlocks: Int
    let maxBlocksPerSecond: Int
    var captureLimits: CaptureLimits {
        CaptureLimits(blockSize: 16, maxBlocksPerFrame: maxBlocks, maxBlocksPerSecond: maxBlocksPerSecond)
    }
    private init(_ profile: CFString, _ frame: Int, _ second: Int) {
        self.profile = profile
        maxBlocks = frame
        maxBlocksPerSecond = second
    }
    static let levels: [Int: H264HighLevel] = [
        0x1e: H264HighLevel(kVTProfileLevel_H264_High_3_0, 1620, 40500),
        0x1f: H264HighLevel(kVTProfileLevel_H264_High_3_1, 3600, 108000),
        0x20: H264HighLevel(kVTProfileLevel_H264_High_3_2, 5120, 216000),
        0x28: H264HighLevel(kVTProfileLevel_H264_High_4_0, 8192, 245760),
        0x29: H264HighLevel(kVTProfileLevel_H264_High_4_1, 8192, 245760),
        0x2a: H264HighLevel(kVTProfileLevel_H264_High_4_2, 8704, 522240),
        0x32: H264HighLevel(kVTProfileLevel_H264_High_5_0, 22080, 589824),
        0x33: H264HighLevel(kVTProfileLevel_H264_High_5_1, 36864, 983040),
        0x34: H264HighLevel(kVTProfileLevel_H264_High_5_2, 36864, 2073600),
        0x3c: H264HighLevel(kVTProfileLevel_H264_High_AutoLevel, 139264, 4177920),
        0x3d: H264HighLevel(kVTProfileLevel_H264_High_AutoLevel, 139264, 8355840),
        0x3e: H264HighLevel(kVTProfileLevel_H264_High_AutoLevel, 139264, 16711680)
    ]

    static func floorMatch(_ levelIdc: Int) -> H264HighLevel {
        let key = levels.keys.filter { $0 <= levelIdc }.max() ?? levels.keys.min()!
        return levels[key]!
    }
}

final class MediaCapture: NSObject, SCStreamOutput, SCStreamDelegate {
    private let transport: TailRTCSession
    private let queue = DispatchQueue(label: "TailRemote.capture", qos: .userInteractive)
    @HostActor private(set) var stream: SCStream?
    @HostActor private var config: SCStreamConfiguration?
    private var nativePixelSize = (width: 2, height: 2)
    private var fps = 60
    private var limits: CaptureLimits!
    private var maxSize: (width: Int, height: Int)?
    private var showCursor = false
    private var queueColor: MediaColor = .standard
    private var queueColorTransition = false
    private(set) var displayID: CGDirectDisplayID = 0
    #if !TAILREMOTE_RELEASE_APP
    var trace: FrameTrace?
    #endif
    var didStop: (() -> Void)?

    // Capture-queue state.
    private static let frameStatusKey: CFString = SCStreamFrameInfo.status.rawValue as CFString
    #if !TAILREMOTE_RELEASE_APP
    private static let frameDisplayTimeKey: CFString = SCStreamFrameInfo.displayTime.rawValue as CFString
    #endif
    private static let settleIntervalsMs = [28, 35, 45, 55, 65, 80, 95, 110, 120]
    private static let initialDropRetryDelayMs = 30
    private static let postStopDropRetryDelayMs = 4
    private static let maxDropRetries = 96
    private var awaitingFirstPicture = true
    private var forceNextKeyframe = false
    private var firstPictureBuffer: CVPixelBuffer?
    private var lastPixelBuffer: CVPixelBuffer?
    private var lastSubmissionNs: Int64 = 0
    private var lastContentFrameNs: Int64 = 0
    private var lastContentHostNs: Int64 = 0
    private var lastFrameWasMotion = false
    private var queueFps: Int = 60
    private var recentMotionIntervalMs: Int = 0
    private var settleFramesRemaining = 0
    private var settleArmed = false
    private var settleTimer: DispatchSourceTimer?
    private var dropRetriesRemaining = 0
    private var dropRetryTimer: DispatchSourceTimer?
    private var inPostStopPhase = false
    private var activeStreamID: ObjectIdentifier?

    deinit {
        settleTimer?.cancel()
        dropRetryTimer?.cancel()
    }

    func viewerHasPicture() {
        queue.async {
            self.awaitingFirstPicture = false
            self.firstPictureBuffer = nil
        }
    }

    func stop() {
        queue.async {
            self.cancelSettleTimerLocked()
            self.cancelDropRetryTimerLocked()
            self.inPostStopPhase = false
            self.lastFrameWasMotion = false
            self.lastContentHostNs = 0
            self.firstPictureBuffer = nil
            self.lastPixelBuffer = nil
        }
    }

    private func activateStream(_ streamID: ObjectIdentifier, color: MediaColor) {
        queue.async {
            self.activeStreamID = streamID
            self.queueColor = color
            self.queueColorTransition = false
        }
    }

    private func clearActiveStream(matching streamID: ObjectIdentifier? = nil) {
        queue.async {
            if streamID == nil || self.activeStreamID == streamID {
                self.activeStreamID = nil
            }
        }
    }

    @HostActor
    func detachStream() -> SCStream? {
        transport.advanceVideoEncoderGeneration()
        let current = stream
        stream = nil
        config = nil
        clearActiveStream()
        return current
    }

    func resetFrameStateForRestart() {
        transport.advanceVideoEncoderGeneration()
        queue.async {
            self.disarmSettleTimerLocked()
            self.cancelDropRetryTimerLocked()
            self.inPostStopPhase = false
            self.lastFrameWasMotion = false
            self.lastContentHostNs = 0
            self.firstPictureBuffer = nil
            self.lastPixelBuffer = nil
            self.forceNextKeyframe = true
        }
    }

    @HostActor
    func removeOutput(from stream: SCStream) {
        try? stream.removeStreamOutput(self, type: .screen)
    }

    func requestKeyframe() {
        queue.async {
            guard let image = self.lastPixelBuffer else { return }
            self.dropRetriesRemaining = max(self.dropRetriesRemaining, Self.maxDropRetries)
            self.transport.setPostStopSettle(false)
            if self.pushFrameLocked(image, timestampNs: Self.monotonicHostNs(), forceKeyFrame: true),
               self.transport.adaptiveHEVC {
                self.scheduleNextSettleLocked()
            }
        }
    }

    private func activeFrameIntervalMsLocked() -> Int {
        let configuredMs = Int(ceil(1000.0 / Double(max(1, queueFps))))
        return max(configuredMs, recentMotionIntervalMs)
    }

    private func postStopQuietDelayMsLocked() -> Int {
        let frameMs = activeFrameIntervalMsLocked()
        return lastFrameWasMotion
            ? max(Self.initialDropRetryDelayMs, frameMs * 2 + 12)
            : Self.initialDropRetryDelayMs
    }

    func noteFrameDropped() {
        queue.async { [weak self] in
            guard let self, self.lastPixelBuffer != nil, self.dropRetriesRemaining > 0 else { return }
            let initialDelayMs = self.postStopQuietDelayMsLocked()
            let delayMs = self.inPostStopPhase ? Self.postStopDropRetryDelayMs : initialDelayMs
            self.dropRetriesRemaining -= 1
            self.settleArmed = false
            self.settleTimer?.schedule(deadline: .distantFuture)
            self.dropRetryTimer?.cancel()
            let timer = DispatchSource.makeTimerSource(queue: self.queue)
            timer.schedule(deadline: .now() + .milliseconds(delayMs), leeway: .milliseconds(2))
            timer.setEventHandler { [weak self] in
                guard let self else { return }
                self.dropRetryTimer = nil
                guard let image = self.lastPixelBuffer else { return }
                let nowNs = Self.monotonicHostNs()
                let quietMs = self.postStopQuietDelayMsLocked()
                let isQuiet = self.inPostStopPhase
                    || !self.lastFrameWasMotion
                    || (nowNs - self.lastContentHostNs) >= Int64(quietMs) * 1_000_000
                if isQuiet {
                    self.inPostStopPhase = true
                    self.transport.setPostStopSettle(true)
                }
                self.pushFrameLocked(image, timestampNs: nowNs, forceKeyFrame: false)
                self.scheduleNextSettleLocked()
            }
            self.dropRetryTimer = timer
            timer.resume()
        }
    }

    private static func monotonicHostNs() -> Int64 {
        CMTimeConvertScale(CMClockGetTime(CMClockGetHostTimeClock()), timescale: 1_000_000_000, method: .default).value
    }

    @discardableResult
    private func pushFrameLocked(_ image: CVPixelBuffer, timestampNs: Int64, forceKeyFrame: Bool) -> Bool {
        let stampNs = max(lastSubmissionNs + 1_000_000, timestampNs)
        lastSubmissionNs = stampNs
        return transport.pushVideoFrame(image, timestampNs: stampNs, forceKeyFrame: forceKeyFrame)
    }

    private func disarmSettleTimerLocked() {
        settleArmed = false
        settleFramesRemaining = 0
        settleTimer?.schedule(deadline: .distantFuture)
    }

    private func cancelSettleTimerLocked() {
        settleArmed = false
        settleFramesRemaining = 0
        settleTimer?.cancel()
        settleTimer = nil
    }

    private func cancelDropRetryTimerLocked() {
        dropRetryTimer?.cancel()
        dropRetryTimer = nil
    }

    private func ensureSettleTimerLocked() -> DispatchSourceTimer {
        if let timer = settleTimer { return timer }
        let timer = DispatchSource.makeTimerSource(queue: queue)
        timer.schedule(deadline: .distantFuture)
        timer.setEventHandler { [weak self] in
            guard let self else { return }
            guard self.settleArmed else { return }
            guard let image = self.lastPixelBuffer else { self.disarmSettleTimerLocked(); return }
            switch self.transport.refinement() {
            case .done: self.disarmSettleTimerLocked(); return
            case .wait(let seconds): self.armSettleLocked(seconds); return
            case .ready: break
            case nil:
                guard self.settleFramesRemaining > 0 else { self.disarmSettleTimerLocked(); return }
                self.settleFramesRemaining -= 1
            }
            self.inPostStopPhase = true
            self.transport.setPostStopSettle(true)
            if self.pushFrameLocked(image, timestampNs: Self.monotonicHostNs(), forceKeyFrame: false)
                || self.settleFramesRemaining > 0 {
                self.scheduleNextSettleLocked()
            } else {
                self.disarmSettleTimerLocked()
            }
        }
        timer.resume()
        settleTimer = timer
        return timer
    }

    private func armSettleLocked(_ delay: Double) {
        settleArmed = true
        ensureSettleTimerLocked().schedule(deadline: .now() + delay, leeway: .milliseconds(1))
    }

    private func scheduleNextSettleLocked() {
        if let advice = transport.refinement() {
            settleFramesRemaining = 0
            switch advice {
            case .ready: armSettleLocked(0)
            case .wait(let seconds): armSettleLocked(seconds)
            case .done: disarmSettleTimerLocked()
            }
            return
        }
        guard settleFramesRemaining > 0, lastPixelBuffer != nil else {
            disarmSettleTimerLocked()
            return
        }
        let step = Self.settleIntervalsMs.count - settleFramesRemaining
        let delayMs = step == 0
            ? max(Self.settleIntervalsMs[0], postStopQuietDelayMsLocked())
            : Self.settleIntervalsMs[step]
        settleArmed = true
        ensureSettleTimerLocked().schedule(deadline: .now() + .milliseconds(delayMs), leeway: .milliseconds(5))
    }

    init(transport: TailRTCSession) {
        self.transport = transport
    }

    @HostActor
    private func makeFilter(for display: SCDisplay, content: SCShareableContent) -> SCContentFilter {
        let excludedIDs = PrivacyScreen.shared.currentExcludedWindowIDs()
        let myPID = getpid()
        let curtainTitle = PrivacyScreen.curtainWindowTitle
        let excludedWindows = content.windows.filter { window in
            excludedIDs.contains(window.windowID)
                || (window.owningApplication?.processID == myPID && window.title == curtainTitle)
        }
        return SCContentFilter(display: display, excludingWindows: excludedWindows)
    }

    @HostActor
    func refreshContentFilter() async throws {
        guard let stream, displayID != 0 else { return }
        let content = try await SCShareableContent.excludingDesktopWindows(false, onScreenWindowsOnly: true)
        try Task.checkCancellation()
        guard let display = content.displays.first(where: { $0.displayID == displayID }) else { return }
        let filter = makeFilter(for: display, content: content)
        try await stream.updateContentFilter(filter)
    }

    @HostActor
    func prepare(displayID: CGDirectDisplayID, fps: Int, limits: CaptureLimits,
                 maxSize: (width: Int, height: Int)? = nil, showCursor: Bool = false) async throws {
        let generation = transport.advanceVideoEncoderGeneration()
        self.fps = fps
        setCaptureRate(fps)
        self.limits = limits
        self.maxSize = maxSize
        self.showCursor = showCursor
        self.displayID = displayID
        let content = try await SCShareableContent.excludingDesktopWindows(false, onScreenWindowsOnly: true)
        try Task.checkCancellation()
        guard let display = content.displays.first(where: { $0.displayID == displayID }) else {
            throw MediaError("The selected display is no longer available.")
        }
        let filter = makeFilter(for: display, content: content)
        let (pixelWidth, pixelHeight) = Self.pixelSize(for: display, filter: filter, displayID: displayID)
        let color = MediaColor.capture(displayID: displayID, hdr: transport.hdrNegotiated)
        let config = SCStreamConfiguration()
        nativePixelSize = (pixelWidth, pixelHeight)
        applyFittedSize(to: config)
        color.apply(to: config)
        config.minimumFrameInterval = Self.minimumFrameInterval(for: fps)
        config.queueDepth = 6
        config.showsCursor = showCursor
        let width = config.width, height = config.height
        let transport = self.transport
        DispatchQueue.global(qos: .userInteractive).async {
            transport.prepareVideoEncoder(width: width, height: height, color: color, generation: generation)
        }
        let stream = SCStream(filter: filter, configuration: config, delegate: self)
        let streamID = ObjectIdentifier(stream)
        activateStream(streamID, color: color)
        do {
            try stream.addStreamOutput(self, type: .screen, sampleHandlerQueue: queue)
        } catch {
            clearActiveStream(matching: streamID)
            throw error
        }
        if Task.isCancelled {
            clearActiveStream(matching: streamID)
            try? stream.removeStreamOutput(self, type: .screen)
            throw CancellationError()
        }
        self.config = config
        self.stream = stream
    }

    @HostActor
    func reprepare(displayID: CGDirectDisplayID) async throws {
        guard let limits else { throw MediaError("Capture stream is not configured.") }
        try await prepare(displayID: displayID, fps: fps, limits: limits, maxSize: maxSize, showCursor: showCursor)
    }

    static func minimumFrameInterval(for fps: Int) -> CMTime {
        let clamped = max(1, fps)
        return CMTime(value: 85, timescale: CMTimeScale(clamped * 100))
    }

    static func fittedPixelSize(width: Int, height: Int, fps: Int, limits: CaptureLimits,
                                maxSize: (width: Int, height: Int)? = nil) -> (Int, Int) {
        let width = max(2, width / 2 * 2), height = max(2, height / 2 * 2)
        let maxW = (maxSize?.width ?? 0) > 0 ? maxSize!.width : Int.max
        let maxH = (maxSize?.height ?? 0) > 0 ? maxSize!.height : Int.max
        let budget = min(limits.maxBlocksPerFrame, limits.maxBlocksPerSecond / fps)
        func fits(_ w: Int, _ h: Int) -> Bool {
            w <= maxW && h <= maxH &&
                ((w + limits.blockSize - 1) / limits.blockSize) *
                ((h + limits.blockSize - 1) / limits.blockSize) <= budget
        }
        if fits(width, height) { return (width, height) }
        // Search a proportional scale and round each output dimension to even pixels.
        var low = 0.0, high = 1.0
        for _ in 0..<50 {
            let scale = (low + high) / 2
            let w = max(2, Int(Double(width) * scale) / 2 * 2)
            let h = max(2, Int(Double(height) * scale) / 2 * 2)
            if fits(w, h) { low = scale } else { high = scale }
        }
        let w = max(2, Int(Double(width) * low) / 2 * 2)
        let h = max(2, Int(Double(height) * low) / 2 * 2)
        // Use the exact source aspect ratio when it fits in the even pixel grid.
        var a = width, b = height
        while b != 0 { (a, b) = (b, a % b) }
        let unitWidth = width / a * 2, unitHeight = height / a * 2
        let units = min(w / unitWidth, h / unitHeight)
        if units > 0 { return (unitWidth * units, unitHeight * units) }
        return (w, h)
    }

    private func applyFittedSize(to config: SCStreamConfiguration) {
        let (width, height) = Self.fittedPixelSize(width: nativePixelSize.width, height: nativePixelSize.height,
                                                  fps: fps, limits: limits, maxSize: maxSize)
        config.width = width
        config.height = height
    }

    private static func pixelSize(for display: SCDisplay, filter: SCContentFilter, displayID: CGDirectDisplayID) -> (Int, Int) {
        let width: CGFloat
        let height: CGFloat
        if #available(macOS 14.0, *) {
            width = filter.contentRect.width * CGFloat(filter.pointPixelScale)
            height = filter.contentRect.height * CGFloat(filter.pointPixelScale)
        } else if let mode = CGDisplayCopyDisplayMode(displayID) {
            width = CGFloat(mode.pixelWidth)
            height = CGFloat(mode.pixelHeight)
        } else {
            width = CGFloat(display.width)
            height = CGFloat(display.height)
        }
        return (max(2, Int(width.rounded()) / 2 * 2), max(2, Int(height.rounded()) / 2 * 2))
    }

    @HostActor
    func refreshGeometry() async throws {
        guard let stream, let config, displayID != 0 else { return }
        let content = try await SCShareableContent.excludingDesktopWindows(false, onScreenWindowsOnly: true)
        try Task.checkCancellation()
        guard let display = content.displays.first(where: { $0.displayID == displayID }) else { return }
        let filter = makeFilter(for: display, content: content)
        let (pixelWidth, pixelHeight) = Self.pixelSize(for: display, filter: filter, displayID: displayID)
        let color = MediaColor.capture(displayID: displayID, hdr: transport.hdrNegotiated)
        let previousColor = MediaColor(configuration: config)
        let gamutChanged = color != previousColor
        transport.advanceVideoEncoderGeneration()
        nativePixelSize = (pixelWidth, pixelHeight)
        applyFittedSize(to: config)
        color.apply(to: config)
        if gamutChanged {
            setColorTransition(true)
        }
        do {
            try await stream.updateContentFilter(filter)
            try await stream.updateConfiguration(config)
            if gamutChanged {
                applyDisplayState(color: color, fps: self.fps)
            }
        } catch {
            previousColor.apply(to: config)
            if gamutChanged {
                setColorTransition(false)
            }
            throw error
        }
    }

    private func setColorTransition(_ active: Bool) {
        queue.async { self.queueColorTransition = active }
    }

    private func applyDisplayState(color: MediaColor, fps: Int) {
        queue.async {
            self.queueColor = color
            self.queueColorTransition = false
            self.queueFps = max(1, fps)
            self.recentMotionIntervalMs = 0
            self.disarmSettleTimerLocked()
            self.cancelDropRetryTimerLocked()
            self.firstPictureBuffer = nil
            self.lastPixelBuffer = nil
            self.forceNextKeyframe = true
        }
    }

    private func setCaptureRate(_ fps: Int) {
        queue.async {
            self.queueFps = max(1, fps)
            self.recentMotionIntervalMs = 0
        }
    }

    @HostActor
    func switchDisplay(to newDisplayID: CGDirectDisplayID, fps: Int? = nil, showCursor: Bool? = nil) async throws {
        guard let stream, let config else { throw MediaError("Capture stream is not active.") }
        let content = try await SCShareableContent.excludingDesktopWindows(false, onScreenWindowsOnly: true)
        guard let display = content.displays.first(where: { $0.displayID == newDisplayID }) else {
            throw MediaError("Display not found.")
        }
        let filter = makeFilter(for: display, content: content)
        let (pixelWidth, pixelHeight) = Self.pixelSize(for: display, filter: filter, displayID: newDisplayID)
        let color = MediaColor.capture(displayID: newDisplayID, hdr: transport.hdrNegotiated)
        let prevDisplayID = self.displayID
        let prevNativeSize = self.nativePixelSize
        let prevFps = self.fps
        let prevShowsCursor = config.showsCursor
        let previousColor = MediaColor(configuration: config)
        let gamutChanged = color != previousColor
        transport.advanceVideoEncoderGeneration()
        self.displayID = newDisplayID
        self.nativePixelSize = (pixelWidth, pixelHeight)
        if let fps {
            self.fps = fps
            config.minimumFrameInterval = Self.minimumFrameInterval(for: fps)
        }
        if let showCursor {
            self.showCursor = showCursor
            config.showsCursor = showCursor
        }
        color.apply(to: config)
        applyFittedSize(to: config)
        if gamutChanged {
            setColorTransition(true)
        }
        var configUpdated = false
        do {
            try await stream.updateConfiguration(config)
            configUpdated = true
            applyDisplayState(color: color, fps: self.fps)
            try await stream.updateContentFilter(filter)
        } catch {
            self.displayID = prevDisplayID
            self.nativePixelSize = prevNativeSize
            self.fps = prevFps
            self.showCursor = prevShowsCursor
            config.minimumFrameInterval = Self.minimumFrameInterval(for: prevFps)
            config.showsCursor = prevShowsCursor
            applyFittedSize(to: config)
            if configUpdated {
                let appliedColor = MediaColor(configuration: config)
                previousColor.apply(to: config)
                if gamutChanged {
                    setColorTransition(true)
                }
                do {
                    try await stream.updateConfiguration(config)
                    applyDisplayState(color: previousColor, fps: prevFps)
                } catch {
                    appliedColor.apply(to: config)
                    setColorTransition(false)
                }
            } else {
                previousColor.apply(to: config)
                if gamutChanged {
                    setColorTransition(false)
                }
            }
            throw error
        }
    }

    @HostActor
    func update(fps: Int? = nil, showCursor: Bool? = nil,
                updateMaxSize: Bool = false, maxSize: (width: Int, height: Int)? = nil) async throws {
        if updateMaxSize { self.maxSize = maxSize }
        if let fps {
            transport.advanceVideoEncoderGeneration()
            self.fps = fps
            setCaptureRate(fps)
        }
        if let showCursor {
            self.showCursor = showCursor
        }
        guard let stream, let config else { return }
        if fps != nil || updateMaxSize { applyFittedSize(to: config) }
        if let fps {
            config.minimumFrameInterval = Self.minimumFrameInterval(for: fps)
        }
        if let showCursor {
            config.showsCursor = showCursor
        }
        try await stream.updateConfiguration(config)
    }

    func pushCapturedFrame(_ image: CVPixelBuffer, timestampNs: Int64, forceKeyFrame: Bool = false) {
        queue.async {
            self.handleCapturedFrameLocked(image, timestampNs: timestampNs, forceKeyFrame: forceKeyFrame)
        }
    }

    private func handleCapturedFrameLocked(_ image: CVPixelBuffer, timestampNs: Int64, forceKeyFrame: Bool) {
        let deltaNs = lastContentFrameNs > 0 ? (timestampNs - lastContentFrameNs) : 0
        let isMotion = lastContentFrameNs > 0 && deltaNs <= 300_000_000
        if deltaNs > 0 && deltaNs <= 60_000_000 {
            recentMotionIntervalMs = Int((deltaNs + 999_999) / 1_000_000)
        }
        lastContentFrameNs = timestampNs
        lastContentHostNs = Self.monotonicHostNs()
        lastFrameWasMotion = isMotion
        lastPixelBuffer = image
        cancelDropRetryTimerLocked()
        inPostStopPhase = false
        transport.setPostStopSettle(false)
        dropRetriesRemaining = Self.maxDropRetries
        settleFramesRemaining = isMotion ? Self.settleIntervalsMs.count : 0
        if !transport.adaptiveHEVC { scheduleNextSettleLocked() }
        let keyframe = forceKeyFrame || forceNextKeyframe
        forceNextKeyframe = false
        pushFrameLocked(image, timestampNs: timestampNs, forceKeyFrame: keyframe)
        if transport.adaptiveHEVC { scheduleNextSettleLocked() }
    }

    func stream(_ stream: SCStream, didOutputSampleBuffer sample: CMSampleBuffer, of type: SCStreamOutputType) {
        guard activeStreamID == ObjectIdentifier(stream), !queueColorTransition else { return }
        guard type == .screen, sample.isValid,
              let attachments = CMSampleBufferGetSampleAttachmentsArray(sample, createIfNecessary: false),
              CFArrayGetCount(attachments) > 0,
              let dictPtr = CFArrayGetValueAtIndex(attachments, 0) else { return }
        let dict = Unmanaged<CFDictionary>.fromOpaque(dictPtr).takeUnretainedValue()
        let statusKeyPtr = Unmanaged.passUnretained(Self.frameStatusKey).toOpaque()
        guard let statusValPtr = CFDictionaryGetValue(dict, statusKeyPtr),
              CFGetTypeID(Unmanaged<CFTypeRef>.fromOpaque(statusValPtr).takeUnretainedValue()) == CFNumberGetTypeID() else { return }
        let statusNum = Unmanaged<CFNumber>.fromOpaque(statusValPtr).takeUnretainedValue()
        var status = 0
        guard CFNumberGetValue(statusNum, .nsIntegerType, &status) else { return }
        let stamp = CMTimeConvertScale(sample.presentationTimeStamp, timescale: 1_000_000_000, method: .default)
        #if !TAILREMOTE_RELEASE_APP
        let entered = trace == nil ? 0 : FrameTrace.nowMs
        var displayed: Double = 0
        if trace != nil {
            let displayTimeKeyPtr = Unmanaged.passUnretained(Self.frameDisplayTimeKey).toOpaque()
            if let dtValPtr = CFDictionaryGetValue(dict, displayTimeKeyPtr),
               CFGetTypeID(Unmanaged<CFTypeRef>.fromOpaque(dtValPtr).takeUnretainedValue()) == CFNumberGetTypeID() {
                let dtNum = Unmanaged<CFNumber>.fromOpaque(dtValPtr).takeUnretainedValue()
                var hostTime: Int64 = 0
                if CFNumberGetValue(dtNum, .sInt64Type, &hostTime) {
                    displayed = CMClockMakeHostTimeFromSystemUnits(UInt64(bitPattern: hostTime)).seconds * 1000
                }
            }
        }
        #endif
        switch SCFrameStatus(rawValue: status) {
        case .complete, .started:
            guard let image = sample.imageBuffer else {
                #if !TAILREMOTE_RELEASE_APP
                trace?.append("\(Double(stamp.value) / 1_000_000),\(entered),0,\(status),\(displayed)")
                #endif
                return
            }
            queueColor.tag(image)
            if awaitingFirstPicture { firstPictureBuffer = image }
            handleCapturedFrameLocked(image, timestampNs: stamp.value, forceKeyFrame: false)
        case .idle:
            guard stamp.value - lastSubmissionNs >= 250_000_000, let image = firstPictureBuffer else {
                #if !TAILREMOTE_RELEASE_APP
                trace?.append("\(Double(stamp.value) / 1_000_000),\(entered),0,\(status),\(displayed)")
                #endif
                return
            }
            let keyframe = forceNextKeyframe
            forceNextKeyframe = false
            pushFrameLocked(image, timestampNs: stamp.value, forceKeyFrame: keyframe)
        default:
            disarmSettleTimerLocked()
            cancelDropRetryTimerLocked()
            firstPictureBuffer = nil
            lastPixelBuffer = nil
            #if !TAILREMOTE_RELEASE_APP
            trace?.append("\(Double(stamp.value) / 1_000_000),\(entered),0,\(status),\(displayed)")
            #endif
            return
        }
        #if !TAILREMOTE_RELEASE_APP
        trace?.append("\(Double(stamp.value) / 1_000_000),\(entered),\(FrameTrace.nowMs),\(status),\(displayed)")
        #endif
    }

    func stream(_ stream: SCStream, didStopWithError error: Error) {
        let stoppedID = ObjectIdentifier(stream)
        queue.async { [weak self] in
            guard let self, self.activeStreamID == stoppedID else { return }
            self.activeStreamID = nil
            self.cancelSettleTimerLocked()
            self.cancelDropRetryTimerLocked()
            self.firstPictureBuffer = nil
            self.lastPixelBuffer = nil
            NSLog("Screen capture stopped: %@", error.localizedDescription)
            self.didStop?()
        }
    }
}
