import CoreVideo
import Foundation

enum MediaTransportBackendKind: String, Sendable {
    case tailrtc = "tailrtc"
}

struct MediaTransportOfferOptions {
    let sdp: String
    let fps: Int
    let maxBitrateMbps: Int?
    let codec: String?
    let preferredCodec: String?
    let hevcLevel: Int?
    let audio: Bool
    let hostIPs: [String]
    let direct: Bool
    let traceEventLogPath: String?
    let fixedBenchmarkBitrateBps: Int?

    init(
        sdp: String,
        fps: Int,
        maxBitrateMbps: Int? = nil,
        codec: String? = nil,
        preferredCodec: String? = nil,
        hevcLevel: Int? = nil,
        audio: Bool = false,
        hostIPs: [String],
        direct: Bool = false,
        traceEventLogPath: String? = nil,
        fixedBenchmarkBitrateBps: Int? = nil
    ) {
        self.sdp = sdp
        self.fps = fps
        self.maxBitrateMbps = maxBitrateMbps
        self.codec = codec
        self.preferredCodec = preferredCodec
        self.hevcLevel = hevcLevel
        self.audio = audio
        self.hostIPs = hostIPs
        self.direct = direct
        self.traceEventLogPath = traceEventLogPath
        self.fixedBenchmarkBitrateBps = fixedBenchmarkBitrateBps
    }
}

struct MediaTransportAnswerResult {
    let sdp: String
    let captureLimits: CaptureLimits
}

struct MediaTransportSessionSnapshot {
    let connectionState: String
    let iceState: String
    let encoder: String?
    let width: Int?
    let height: Int?
    let framesEncoded: Int?
    let fps: Double?
}

/// Minimal zero-overhead transport session boundary between TailRemote's session/capture/UI
/// orchestration and the underlying WebRTC transport engine.
protocol MediaTransportSession: AnyObject {
    @HostActor var hasAudio: Bool { get }

    @HostActor var onConnected: (() -> Void)? { get set }
    @HostActor var onDisconnected: (() -> Void)? { get set }
    @HostActor var onDataChannelOpen: ((String) -> Void)? { get set }
    @HostActor var onDataChannelMessage: ((Data) -> Void)? { get set }

    /// Thread-safe hot-path callbacks invoked from encoder/RTCP threads.
    var onFrameDropped: (() -> Void)? { get set }
    var onKeyframeRequest: (() -> Void)? { get set }

    @HostActor func negotiateOffer(
        _ options: MediaTransportOfferOptions,
        onNegotiated: ((CaptureLimits) async throws -> Void)?
    ) async throws -> MediaTransportAnswerResult

    @HostActor func renegotiateAudio(offerSDP: String) async throws -> String?
    @HostActor func updateStream(maxBitrateMbps: Int?, updateBitrate: Bool, fps: Int?) -> Bool
    @HostActor @discardableResult func sendDataChannelText(_ text: String) -> Bool
    @HostActor func snapshot() async -> MediaTransportSessionSnapshot
    @HostActor func stats(includeExtended: Bool) async -> [String: Any]
    @HostActor func close()

    /// Hot-path video frame submission. Thread-safe; may be called from capture or generator queues.
    func pushVideoFrame(_ pixelBuffer: CVPixelBuffer, timestampNs: Int64, forceKeyFrame: Bool)

    /// Hot-path 48 kHz stereo interleaved Int16 PCM submission for synthetic/external audio feeds.
    func pushAudioPCM(_ interleavedInt16: UnsafeBufferPointer<Int16>, hostTime: UInt64)

    /// Hints whether subsequent frames are static post-stop settle refinements (low cadence)
    /// vs live capture frames (full targetFps). Thread-safe.
    func setPostStopSettle(_ active: Bool)
}

extension MediaTransportSession {
    func setPostStopSettle(_ active: Bool) {}
}

protocol MediaTransportBackend: AnyObject {
    var kind: MediaTransportBackendKind { get }
    var supportedCodecs: [String] { get }

    @HostActor func makeSession() throws -> any MediaTransportSession
}

#if !TAILREMOTE_RELEASE_APP
enum MediaTransportRegistry {
    typealias BackendFactory = (_ useSystemAudioCapture: Bool) -> any MediaTransportBackend

    private static let lock = NSLock()
    private static var factories: [MediaTransportBackendKind: BackendFactory] = [
        .tailrtc: { useSystemAudioCapture in
            TailRTCBackend(useSystemAudioCapture: useSystemAudioCapture)
        }
    ]

    static func register(_ kind: MediaTransportBackendKind, factory: @escaping BackendFactory) {
        lock.withLock {
            factories[kind] = factory
        }
    }

    static func isRegistered(_ kind: MediaTransportBackendKind) -> Bool {
        lock.withLock {
            factories[kind] != nil
        }
    }

    static func configuredKind(
        environment: [String: String] = ProcessInfo.processInfo.environment
    ) -> MediaTransportBackendKind {
        guard let raw = environment["TAILREMOTE_MEDIA_BACKEND"]?.trimmingCharacters(in: .whitespacesAndNewlines).lowercased(),
              !raw.isEmpty else {
            return .tailrtc
        }
        if raw == "lite" {
            return .tailrtc
        }
        return MediaTransportBackendKind(rawValue: raw) ?? .tailrtc
    }

    static func makeBackend(
        kind: MediaTransportBackendKind? = nil,
        useSystemAudioCapture: Bool = true
    ) throws -> any MediaTransportBackend {
        let requested = kind ?? configuredKind()
        if let factory = lock.withLock({ factories[requested] }) {
            return factory(useSystemAudioCapture)
        }
        throw MediaError("Media backend '\(requested.rawValue)' is not registered.")
    }
}
#endif
