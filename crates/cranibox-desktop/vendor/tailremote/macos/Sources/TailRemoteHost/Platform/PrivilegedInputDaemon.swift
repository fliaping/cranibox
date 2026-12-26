import AppKit
import Darwin
import Foundation
import Security
import ServiceManagement

/// Manages the embedded SMAppService LaunchDaemon used to inject HID events on the macOS Lock Screen.
@HostActor
enum PrivilegedDaemonService {
    static let plistName = "com.reddawn.tailremote.daemon.plist"
    nonisolated static let socketDirectory = "/var/run/tailremote"
    nonisolated static let socketPath = "/var/run/tailremote/input.sock"

    static var service: SMAppService {
        SMAppService.daemon(plistName: plistName)
    }

    static var isEnabled: Bool {
        service.status == .enabled
    }

    static func setEnabled(_ enabled: Bool) throws {
        if enabled {
            try service.register()
            if service.status == .requiresApproval {
                SMAppService.openSystemSettingsLoginItems()
            }
        } else {
            try service.unregister()
        }
    }
}

/// Client that forwards input events to the root LaunchDaemon.
final class PrivilegedInputClient: @unchecked Sendable {
    struct LegacySessionState {
        var buttons: Int = 0
        var lastPoint: (x: Double, y: Double)?
        var lastClickButton: UInt8 = 0xFF
        var lastClickTime: TimeInterval = 0
        var lastClickPoint: (x: Double, y: Double) = (0, 0)
        var clickCount: Int = 1
    }

    static let shared = PrivilegedInputClient()
    private let lock = NSLock()
    private var fd: Int32 = -1
    private var sessionStates: [String: LegacySessionState] = [:]

    private init() {}

    private static func buttonMask(for button: UInt8) -> Int {
        switch button {
        case 0: return 1
        case 1: return 4
        case 2: return 2
        case 3: return 8
        case 4: return 16
        default: return 0
        }
    }

    /// Converts binary input frames (0x01-0x06) to legacy JSON payloads with tracked drag, click, and pointer state.
    static func binaryFrameToLegacyJSON(
        _ data: Data,
        state: inout LegacySessionState,
        displayBounds: CGRect = CGRect(x: 0, y: 0, width: 1920, height: 1080),
        now: TimeInterval = ProcessInfo.processInfo.systemUptime
    ) -> String? {
        guard let frame = BinaryInputFrame.decode(data) else { return nil }
        let obj: [String: Any]
        switch frame {
        case .mouseMove(let mods, let x, let y, let seq):
            let nx = Double(x) / 65535.0
            let ny = Double(y) / 65535.0
            state.lastPoint = (nx, ny)
            obj = [
                "type": "pointer",
                "action": "move",
                "x": nx,
                "y": ny,
                "buttons": state.buttons,
                "modifiers": Int(mods),
                "seq": Int(seq),
            ]
        case .mouseButton(let down, let mods, let button, let x, let y, let seq):
            let nx = Double(x) / 65535.0
            let ny = Double(y) / 65535.0
            state.lastPoint = (nx, ny)
            let mask = buttonMask(for: button)
            if down {
                let dxPt = (nx - state.lastClickPoint.x) * displayBounds.width
                let dyPt = (ny - state.lastClickPoint.y) * displayBounds.height
                let adjacent = hypot(dxPt, dyPt) < 5.0
                if button == state.lastClickButton && (now - state.lastClickTime) < 0.5 && adjacent {
                    state.clickCount = min(3, state.clickCount + 1)
                } else {
                    state.clickCount = 1
                }
                state.lastClickButton = button
                state.lastClickTime = now
                state.lastClickPoint = (nx, ny)
                state.buttons |= mask
            } else {
                state.buttons &= ~mask
            }
            obj = [
                "type": "pointer",
                "action": down ? "down" : "up",
                "button": Int(button),
                "clickCount": state.clickCount,
                "x": nx,
                "y": ny,
                "modifiers": Int(mods),
                "seq": Int(seq),
            ]
        case .wheel(let mods, let isPixel, let hasCoords, let x, let y, let dx, let dy):
            let point: (x: Double, y: Double)
            if hasCoords {
                point = (Double(x) / 65535.0, Double(y) / 65535.0)
                state.lastPoint = point
            } else if let tracked = state.lastPoint {
                point = tracked
            } else if let loc = CGEvent(source: nil)?.location, displayBounds.width > 0, displayBounds.height > 0 {
                let cx = max(0.0, min(1.0, (loc.x - displayBounds.minX) / displayBounds.width))
                let cy = max(0.0, min(1.0, (loc.y - displayBounds.minY) / displayBounds.height))
                point = (cx, cy)
            } else {
                point = (0.5, 0.5)
            }
            let scale = isPixel ? 1.0 : 10.0
            obj = [
                "type": "wheel",
                "x": point.x,
                "y": point.y,
                "dx": Double(dx) * scale,
                "dy": Double(dy) * scale,
                "modifiers": Int(mods),
            ]
        case .key(let down, let mods, let isRepeat, let code):
            obj = [
                "type": "key",
                "action": down ? "down" : "up",
                "code": code,
                "modifiers": Int(mods),
                "repeat": isRepeat,
            ]
        }
        guard let encoded = try? JSONSerialization.data(withJSONObject: obj),
              let json = String(data: encoded, encoding: .utf8) else {
            return nil
        }
        return json
    }

    static func buildForwardLine(
        sessionID: String,
        display: CGDirectDisplayID,
        data: Data,
        state: inout LegacySessionState,
        now: TimeInterval = ProcessInfo.processInfo.systemUptime
    ) -> String? {
        if data.first != 0x7B {
            let b64 = data.base64EncodedString()
            let rawBounds = CGDisplayBounds(display)
            let bounds = (rawBounds.width > 0 && rawBounds.height > 0)
                ? rawBounds
                : CGRect(x: 0, y: 0, width: 1920, height: 1080)
            if let legacyJSON = binaryFrameToLegacyJSON(data, state: &state, displayBounds: bounds, now: now) {
                return "{\"session\":\"\(sessionID)\",\"display\":\(display),\"payloadB64\":\"\(b64)\",\"payload\":\(legacyJSON)}\n"
            }
            return "{\"session\":\"\(sessionID)\",\"display\":\(display),\"payloadB64\":\"\(b64)\"}\n"
        }
        guard let payload = String(data: data, encoding: .utf8) else { return nil }
        return "{\"session\":\"\(sessionID)\",\"display\":\(display),\"payload\":\(payload)}\n"
    }

    func forward(sessionID: String, display: CGDirectDisplayID, data: Data) -> Bool {
        if data.first == 0x7B {
            var unused = LegacySessionState()
            guard let line = Self.buildForwardLine(sessionID: sessionID, display: display, data: data, state: &unused) else {
                return false
            }
            return sendLine(line)
        }
        return lock.withLock {
            if fd < 0 {
                guard connectLocked() else { return false }
            }
            var nextState = sessionStates[sessionID] ?? LegacySessionState()
            guard let line = Self.buildForwardLine(sessionID: sessionID, display: display, data: data, state: &nextState) else {
                return false
            }
            if sendBytesLocked(line) {
                sessionStates[sessionID] = nextState
                return true
            }
            closeConnectionLocked()
            guard connectLocked() else { return false }
            var freshState = LegacySessionState()
            guard let retryLine = Self.buildForwardLine(sessionID: sessionID, display: display, data: data, state: &freshState) else {
                return false
            }
            guard sendBytesLocked(retryLine) else {
                closeConnectionLocked()
                return false
            }
            sessionStates[sessionID] = freshState
            return true
        }
    }

    func release(sessionID: String) {
        _ = lock.withLock {
            sessionStates.removeValue(forKey: sessionID)
        }
        let line = "{\"session\":\"\(sessionID)\",\"action\":\"release\"}\n"
        _ = sendLine(line, connectIfNeeded: false)
    }

    private func sendBytesLocked(_ line: String) -> Bool {
        guard let bytes = line.data(using: .utf8) else { return false }
        let sent = bytes.withUnsafeBytes { raw -> Int in
            guard let base = raw.baseAddress else { return -1 }
            return Darwin.send(fd, base, bytes.count, MSG_NOSIGNAL_COMPAT)
        }
        return sent == bytes.count
    }

    private func sendLine(_ line: String, connectIfNeeded: Bool = true) -> Bool {
        return lock.withLock {
            if fd < 0 {
                guard connectIfNeeded, connectLocked() else { return false }
            }
            if sendBytesLocked(line) { return true }
            closeConnectionLocked()
            guard connectIfNeeded, connectLocked() else { return false }
            guard sendBytesLocked(line) else {
                closeConnectionLocked()
                return false
            }
            return true
        }
    }

    private var MSG_NOSIGNAL_COMPAT: Int32 { 0 }

    private func connectLocked() -> Bool {
        let sock = Darwin.socket(AF_UNIX, SOCK_STREAM, 0)
        guard sock >= 0 else { return false }
        var nosigpipe: Int32 = 1
        setsockopt(sock, SOL_SOCKET, SO_NOSIGPIPE, &nosigpipe, socklen_t(MemoryLayout<Int32>.size))
        var addr = sockaddr_un()
        addr.sun_family = sa_family_t(AF_UNIX)
        let path = PrivilegedDaemonService.socketPath
        let maxLen = MemoryLayout.size(ofValue: addr.sun_path)
        guard path.utf8.count < maxLen else {
            Darwin.close(sock)
            return false
        }
        _ = withUnsafeMutablePointer(to: &addr.sun_path.0) { ptr in
            path.withCString { cstr in
                strncpy(ptr, cstr, maxLen - 1)
            }
        }
        let result = withUnsafePointer(to: &addr) {
            $0.withMemoryRebound(to: sockaddr.self, capacity: 1) {
                Darwin.connect(sock, $0, socklen_t(MemoryLayout<sockaddr_un>.size))
            }
        }
        if result != 0 {
            Darwin.close(sock)
            return false
        }
        fd = sock
        return true
    }

    private func closeConnectionLocked() {
        if fd >= 0 {
            Darwin.close(fd)
            fd = -1
        }
        sessionStates.removeAll()
    }
}

/// Headless root daemon entry point (`TailRemote --daemon`), registered via SMAppService.daemon.
enum PrivilegedInputDaemon {
    static func run() -> Never {
        signal(SIGPIPE, SIG_IGN)
        let dir = PrivilegedDaemonService.socketDirectory
        mkdir(dir, 0o755)
        chmod(dir, 0o755)
        let path = PrivilegedDaemonService.socketPath
        unlink(path)

        let serverFD = Darwin.socket(AF_UNIX, SOCK_STREAM, 0)
        guard serverFD >= 0 else {
            NSLog("TailRemote daemon: socket() failed (%d)", errno)
            exit(1)
        }

        var addr = sockaddr_un()
        addr.sun_family = sa_family_t(AF_UNIX)
        let maxLen = MemoryLayout.size(ofValue: addr.sun_path)
        _ = withUnsafeMutablePointer(to: &addr.sun_path.0) { ptr in
            path.withCString { cstr in
                strncpy(ptr, cstr, maxLen - 1)
            }
        }
        let bound = withUnsafePointer(to: &addr) {
            $0.withMemoryRebound(to: sockaddr.self, capacity: 1) {
                Darwin.bind(serverFD, $0, socklen_t(MemoryLayout<sockaddr_un>.size))
            }
        }
        guard bound == 0, Darwin.listen(serverFD, 4) == 0 else {
            NSLog("TailRemote daemon: bind/listen failed (%d)", errno)
            Darwin.close(serverFD)
            exit(1)
        }
        chmod(path, 0o666)
        NSLog("TailRemote daemon: listening on %@", path)

        let acceptQueue = DispatchQueue(label: "com.reddawn.tailremote.daemon.accept", qos: .userInteractive)
        let clientQueue = DispatchQueue(label: "com.reddawn.tailremote.daemon.client", qos: .userInteractive, attributes: .concurrent)
        acceptQueue.async {
            while true {
                let clientFD = Darwin.accept(serverFD, nil, nil)
                guard clientFD >= 0 else { continue }
                guard isTrustedTailRemotePeer(clientFD) else {
                    Darwin.close(clientFD)
                    continue
                }
                clientQueue.async {
                    handleClient(clientFD)
                }
            }
        }
        RunLoop.main.run()
        exit(0)
    }

    private static let trustedPeerRequirement: SecRequirement? = {
        var selfCode: SecCode?
        guard SecCodeCopySelf([], &selfCode) == errSecSuccess, let selfCode else { return nil }
        var staticCode: SecStaticCode?
        guard SecCodeCopyStaticCode(selfCode, [], &staticCode) == errSecSuccess, let staticCode else { return nil }
        var requirement: SecRequirement?
        guard SecCodeCopyDesignatedRequirement(staticCode, [], &requirement) == errSecSuccess else { return nil }
        return requirement
    }()

    /// Ensures only a validly signed TailRemote process matching our designated requirement can submit HID events.
    private static func isTrustedTailRemotePeer(_ fd: Int32) -> Bool {
        guard let requirement = trustedPeerRequirement else { return false }
        var token = audit_token_t()
        var len = socklen_t(MemoryLayout<audit_token_t>.size)
        guard getsockopt(fd, SOL_LOCAL, LOCAL_PEERTOKEN, &token, &len) == 0,
              len == socklen_t(MemoryLayout<audit_token_t>.size) else { return false }
        let tokenData = withUnsafeBytes(of: &token) { Data($0) }
        var peerCode: SecCode?
        let attrs = [kSecGuestAttributeAudit: tokenData] as CFDictionary
        guard SecCodeCopyGuestWithAttributes(nil, attrs, [], &peerCode) == errSecSuccess,
              let peerCode else { return false }
        return SecCodeCheckValidity(peerCode, [], requirement) == errSecSuccess
    }

    private static func handleClient(_ fd: Int32) {
        defer { Darwin.close(fd) }
        var buffer = Data()
        let maxBufferBytes = 64 * 1024
        var chunk = [UInt8](repeating: 0, count: 4096)
        var sessions: [String: PlatformInputSession] = [:]

        while true {
            let n = Darwin.read(fd, &chunk, chunk.count)
            if n <= 0 { break }
            if buffer.count + n > maxBufferBytes {
                NSLog("TailRemote daemon: client exceeded max line buffer (%d bytes)", maxBufferBytes)
                break
            }
            buffer.append(chunk, count: n)
            while let newline = buffer.firstIndex(of: 0x0A) {
                let line = buffer.prefix(upTo: newline)
                buffer.removeSubrange(...newline)
                guard !line.isEmpty,
                      let obj = try? JSONSerialization.jsonObject(with: line) as? [String: Any] else {
                    continue
                }
                if (obj["action"] as? String) == "release",
                   let sessionKey = obj["session"] as? String, !sessionKey.isEmpty {
                    DispatchQueue.main.sync {
                        if let session = sessions.removeValue(forKey: sessionKey) {
                            session.releaseHeld()
                        }
                    }
                    continue
                }
                guard let rawDisplay = obj["display"] as? NSNumber else {
                    continue
                }
                let payloadData: Data
                if let b64 = obj["payloadB64"] as? String, let decoded = Data(base64Encoded: b64) {
                    payloadData = decoded
                } else if let payloadObj = obj["payload"],
                          let jsonData = try? JSONSerialization.data(withJSONObject: payloadObj) {
                    payloadData = jsonData
                } else {
                    continue
                }
                let displayID = CGDirectDisplayID(rawDisplay.uint32Value)
                let sessionKey = (obj["session"] as? String).flatMap { $0.isEmpty ? nil : $0 } ?? "display-\(displayID)"
                DispatchQueue.main.sync {
                    PlatformPower.wakeDisplay()
                    let session = sessions[sessionKey] ?? {
                        let created = PlatformInputSession(display: displayID)
                        sessions[sessionKey] = created
                        return created
                    }()
                    session.handleDirect(payloadData)
                }
            }
        }
        DispatchQueue.main.sync {
            for session in sessions.values { session.releaseHeld() }
            sessions.removeAll()
        }
    }
}
