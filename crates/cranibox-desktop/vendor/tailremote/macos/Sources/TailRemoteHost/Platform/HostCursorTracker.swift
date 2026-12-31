import CoreGraphics
import Foundation

/// [CraniBox] Tracks physical host mouse movement on the streamed display (especially
/// when the viewer acts as an extended virtual monitor) and emits lightweight 6-byte
/// binary overlay frames (opcode 0x20) so the viewer sees the host's physical pointer
/// without causing double cursors during remote control.
final class HostCursorTracker: @unchecked Sendable {
    static let wireOpcode: UInt8 = 0x20

    private struct RemoteActivity {
        var uptime: TimeInterval = 0
        var point: CGPoint = .zero
    }

    private static let remoteLock = NSLock()
    private static var lastRemote = RemoteActivity()

    static func noteRemotePointerInput(at point: CGPoint) {
        let now = ProcessInfo.processInfo.systemUptime
        remoteLock.lock()
        lastRemote.uptime = now
        lastRemote.point = point
        remoteLock.unlock()
    }

    private static func remoteSnapshot() -> RemoteActivity {
        remoteLock.lock()
        let snap = lastRemote
        remoteLock.unlock()
        return snap
    }

    private var lastObservedPoint: CGPoint?
    private var lastRemoteSeenUptime: TimeInterval = 0
    private var hostActive: Bool = false
    private var lastSentVisible: Bool = false
    private var lastSentX: UInt16 = 0
    private var lastSentY: UInt16 = 0

    func reset() {
        lastObservedPoint = nil
        lastRemoteSeenUptime = 0
        hostActive = false
        lastSentVisible = false
        lastSentX = 0
        lastSentY = 0
    }

    /// Evaluates current OS cursor position relative to `displayID` and returns a 6-byte
    /// control frame `[0x20, visible, xLo, xHi, yLo, yHi]` only when the state changes.
    func pollFrame(displayID: CGDirectDisplayID) -> Data? {
        guard displayID != 0, let event = CGEvent(source: nil) else { return nil }
        let pt = event.location
        let bounds = CGDisplayBounds(displayID)
        guard bounds.width > 0, bounds.height > 0 else { return nil }

        let now = ProcessInfo.processInfo.systemUptime
        let remote = Self.remoteSnapshot()

        // If the remote viewer sent a new pointer event since our last tick, hand back control
        // immediately so the viewer never sees double cursors.
        if remote.uptime > lastRemoteSeenUptime {
            lastRemoteSeenUptime = remote.uptime
            lastObservedPoint = pt
            hostActive = false
            return emitIfChanged(visible: false, x: 0, y: 0)
        }

        let recentRemote = (now - remote.uptime) < 0.25
        if let prev = lastObservedPoint {
            let moved = hypot(pt.x - prev.x, pt.y - prev.y)
            if moved >= 1.5 {
                let nearRemote = recentRemote && hypot(pt.x - remote.point.x, pt.y - remote.point.y) <= 8.0
                if !nearRemote {
                    hostActive = true
                }
            }
        }
        lastObservedPoint = pt

        let inside = pt.x >= bounds.minX && pt.x < bounds.maxX
            && pt.y >= bounds.minY && pt.y < bounds.maxY

        guard hostActive && inside else {
            return emitIfChanged(visible: false, x: 0, y: 0)
        }

        let nx = min(1.0, max(0.0, (pt.x - bounds.minX) / bounds.width))
        let ny = min(1.0, max(0.0, (pt.y - bounds.minY) / bounds.height))
        let xU16 = UInt16((nx * 65535.0).rounded())
        let yU16 = UInt16((ny * 65535.0).rounded())
        return emitIfChanged(visible: true, x: xU16, y: yU16)
    }

    private func emitIfChanged(visible: Bool, x: UInt16, y: UInt16) -> Data? {
        if visible == lastSentVisible && (!visible || (x == lastSentX && y == lastSentY)) {
            return nil
        }
        lastSentVisible = visible
        lastSentX = x
        lastSentY = y
        return Data([
            Self.wireOpcode,
            visible ? 1 : 0,
            UInt8(x & 0xFF),
            UInt8((x >> 8) & 0xFF),
            UInt8(y & 0xFF),
            UInt8((y >> 8) & 0xFF),
        ])
    }
}
