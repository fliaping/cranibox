import AppKit
import CTailRTC
import Darwin
import Foundation
import Security
import ServiceManagement
import SystemConfiguration

/// Manages the embedded SMAppService LaunchDaemon used to inject HID events on the macOS Lock Screen.
@HostActor
enum PrivilegedDaemonService {
    nonisolated static let plistName = "com.reddawn.tailremote.daemon.plist"
    nonisolated static let socketDirectory = "/var/run/tailremote"
    nonisolated static let socketPath = "/var/run/tailremote/input.sock"

    nonisolated static var service: SMAppService {
        SMAppService.daemon(plistName: plistName)
    }

    static func setEnabled(_ enabled: Bool) throws {
        if enabled {
            try service.register()
        } else {
            try service.unregister()
        }
    }
}

/// Client that forwards length-prefixed binary input frames to the root LaunchDaemon.
final class PrivilegedInputClient: @unchecked Sendable {
    static let shared = PrivilegedInputClient()
    private let socketPath: String
    private let lock = NSLock()
    private var fd: Int32 = -1

    init(socketPath: String = PrivilegedDaemonService.socketPath) {
        self.socketPath = socketPath
    }

    static func buildForwardFrame(
        sessionID: String,
        display: CGDirectDisplayID,
        data: Data
    ) -> Data? {
        guard BinaryInputFrame.decode(data) != nil else { return nil }
        let sessionBytes = Array(sessionID.utf8)
        let maxFrameLen = UInt32(TR_PRIV_IPC_MAX_FRAME_LEN)
        let wireLen = tr_priv_ipc_forward_wire_len(sessionBytes.count, data.count, maxFrameLen)
        guard wireLen > 0 else { return nil }
        var out = Data(count: wireLen)
        var written = 0
        let ok = out.withUnsafeMutableBytes { outRaw -> Bool in
            guard let outBase = outRaw.baseAddress?.assumingMemoryBound(to: UInt8.self) else {
                return false
            }
            return sessionBytes.withUnsafeBufferPointer { sessPtr in
                data.withUnsafeBytes { payRaw in
                    guard let sessBase = sessPtr.baseAddress,
                          let payBase = payRaw.baseAddress?.assumingMemoryBound(to: UInt8.self) else {
                        return false
                    }
                    return tr_priv_ipc_encode_forward(
                        sessBase,
                        sessPtr.count,
                        UInt32(display),
                        payBase,
                        payRaw.count,
                        maxFrameLen,
                        outBase,
                        wireLen,
                        &written
                    )
                }
            }
        }
        guard ok, written == wireLen else { return nil }
        return out
    }

    static func buildReleaseFrame(sessionID: String) -> Data? {
        let sessionBytes = Array(sessionID.utf8)
        let maxFrameLen = UInt32(TR_PRIV_IPC_MAX_FRAME_LEN)
        let wireLen = tr_priv_ipc_release_wire_len(sessionBytes.count, maxFrameLen)
        guard wireLen > 0 else { return nil }
        var out = Data(count: wireLen)
        var written = 0
        let ok = out.withUnsafeMutableBytes { outRaw -> Bool in
            guard let outBase = outRaw.baseAddress?.assumingMemoryBound(to: UInt8.self) else {
                return false
            }
            return sessionBytes.withUnsafeBufferPointer { sessPtr in
                guard let sessBase = sessPtr.baseAddress else { return false }
                return tr_priv_ipc_encode_release(
                    sessBase,
                    sessPtr.count,
                    maxFrameLen,
                    outBase,
                    wireLen,
                    &written
                )
            }
        }
        guard ok, written == wireLen else { return nil }
        return out
    }

    func forward(
        sessionID: String,
        display: CGDirectDisplayID,
        data: Data,
        willSend: (() -> Void)? = nil
    ) -> Bool {
        guard let frame = Self.buildForwardFrame(sessionID: sessionID, display: display, data: data) else {
            return false
        }
        return sendFrame(frame, willSend: willSend)
    }

    func release(sessionID: String) {
        guard let frame = Self.buildReleaseFrame(sessionID: sessionID) else { return }
        _ = sendFrame(frame, connectIfNeeded: false)
    }

    private func sendBytesLocked(_ frame: Data) -> Bool {
        guard fd >= 0, !frame.isEmpty else { return false }
        return frame.withUnsafeBytes { raw -> Bool in
            guard let base = raw.baseAddress else { return false }
            var offset = 0
            while offset < frame.count {
                let sent = Darwin.send(fd, base.advanced(by: offset), frame.count - offset, MSG_NOSIGNAL_COMPAT)
                if sent > 0 {
                    offset += sent
                } else if sent < 0 && errno == EINTR {
                    continue
                } else {
                    return false
                }
            }
            return true
        }
    }

    private func isSocketDisconnectedLocked() -> Bool {
        guard fd >= 0 else { return true }
        var byte: UInt8 = 0
        let r = Darwin.recv(fd, &byte, 1, MSG_PEEK | MSG_DONTWAIT)
        if r == 0 { return true }
        if r < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR {
            return true
        }
        return false
    }

    private func sendFrame(
        _ frame: Data,
        connectIfNeeded: Bool = true,
        willSend: (() -> Void)? = nil
    ) -> Bool {
        return lock.withLock {
            if fd >= 0 && isSocketDisconnectedLocked() {
                closeConnectionLocked()
            }
            if fd < 0 {
                guard connectIfNeeded, connectLocked() else { return false }
            }
            willSend?()
            if sendBytesLocked(frame) { return true }
            closeConnectionLocked()
            guard connectIfNeeded, connectLocked() else { return false }
            guard sendBytesLocked(frame) else {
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
        let path = socketPath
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
    }
}

/// Headless root daemon entry point (`TailRemote --daemon`), registered via SMAppService.daemon.
enum PrivilegedInputDaemon {
    struct BinaryIdentity: Equatable, Sendable {
        let device: dev_t
        let inode: ino_t
        let bundleVersion: String?

        static func capture(atPath path: String) -> BinaryIdentity? {
            guard !path.isEmpty else { return nil }
            var st = stat()
            guard stat(path, &st) == 0 else { return nil }
            return BinaryIdentity(
                device: st.st_dev,
                inode: st.st_ino,
                bundleVersion: readBundleVersion(forExecutablePath: path)
            )
        }

        private static func readBundleVersion(forExecutablePath path: String) -> String? {
            let plistURL = URL(fileURLWithPath: path)
                .deletingLastPathComponent()
                .deletingLastPathComponent()
                .appendingPathComponent("Info.plist")
            guard let data = try? Data(contentsOf: plistURL),
                  let plist = try? PropertyListSerialization.propertyList(from: data, format: nil) as? [String: Any] else {
                return nil
            }
            return plist["CFBundleShortVersionString"] as? String
        }
    }

    static func verifyOnDiskCodeSignature(
        atPath path: String,
        requirement: SecRequirement? = trustedPeerRequirement
    ) -> Bool {
        guard let requirement else { return false }
        var staticCode: SecStaticCode?
        let url = URL(fileURLWithPath: path) as CFURL
        guard SecStaticCodeCreateWithPath(url, [], &staticCode) == errSecSuccess,
              let staticCode else {
            return false
        }
        return SecStaticCodeCheckValidity(staticCode, [], requirement) == errSecSuccess
    }

    static func isBinaryReplaced(
        startup: BinaryIdentity,
        executablePath: String,
        verifySignature: (String) -> Bool = { verifyOnDiskCodeSignature(atPath: $0) }
    ) -> Bool {
        guard let current = BinaryIdentity.capture(atPath: executablePath) else {
            return false
        }
        guard current != startup else {
            return false
        }
        return verifySignature(executablePath)
    }

    private final class RefreshGate: @unchecked Sendable {
        private let lock = NSLock()
        private var triggered = false

        func tryTrigger() -> Bool {
            lock.withLock {
                if triggered { return false }
                triggered = true
                return true
            }
        }
    }

    final class ActiveClientRegistry: @unchecked Sendable {
        private let lock = NSLock()
        private var raw = tr_priv_ipc_registry_t()

        init() {
            tr_priv_ipc_registry_init(&raw)
        }

        func register(
            fd: Int32,
            peerUID: uid_t,
            isAuthorized: (uid_t) -> Bool = { _ in true }
        ) -> tr_priv_ipc_client_token_t? {
            lock.withLock {
                var tok = tr_priv_ipc_client_token_t()
                if tr_priv_ipc_registry_register(&raw, fd, peerUID, isAuthorized(peerUID), &tok) {
                    return tok
                }
                if fd >= 0 {
                    _ = Darwin.shutdown(fd, SHUT_RDWR)
                }
                return nil
            }
        }

        func isActive(_ token: tr_priv_ipc_client_token_t) -> Bool {
            lock.withLock {
                tr_priv_ipc_registry_is_active(&raw, token)
            }
        }

        func authorizeFrame(
            _ token: tr_priv_ipc_client_token_t,
            peerUID: uid_t,
            opcode: UInt8,
            isAuthorized: (uid_t) -> Bool
        ) -> Bool {
            lock.withLock {
                tr_priv_ipc_registry_check_and_mark(&raw, token, isAuthorized(peerUID), opcode)
            }
        }

        @discardableResult
        func finish(_ token: tr_priv_ipc_client_token_t) -> Bool {
            lock.withLock {
                var mustReleaseAll = false
                _ = tr_priv_ipc_registry_finish(&raw, token, &mustReleaseAll)
                return mustReleaseAll
            }
        }

        @discardableResult
        func revokeUnauthorized(isAuthorized: (uid_t) -> Bool) -> [Int32] {
            lock.withLock {
                var revoked: [Int32] = []
                let cap = UInt32(TR_PRIV_IPC_MAX_CLIENTS)
                for i in 0 ..< cap {
                    var uid: UInt32 = 0
                    if tr_priv_ipc_registry_slot_active_uid(&raw, i, &uid),
                       !isAuthorized(uid_t(uid)) {
                        var fd: Int32 = -1
                        if tr_priv_ipc_registry_revoke_slot(&raw, i, &fd), fd >= 0 {
                            _ = Darwin.shutdown(fd, SHUT_RDWR)
                            revoked.append(fd)
                        }
                    }
                }
                return revoked
            }
        }

        @discardableResult
        func stopAndRevokeAll() -> [Int32] {
            lock.withLock {
                let cap = Int(TR_PRIV_IPC_MAX_CLIENTS)
                var fds = [Int32](repeating: -1, count: cap)
                let count = fds.withUnsafeMutableBufferPointer { buf in
                    tr_priv_ipc_registry_stop_all(&raw, buf.baseAddress, buf.count)
                }
                var revoked: [Int32] = []
                revoked.reserveCapacity(count)
                for i in 0 ..< min(count, cap) where fds[i] >= 0 {
                    _ = Darwin.shutdown(fds[i], SHUT_RDWR)
                    revoked.append(fds[i])
                }
                return revoked
            }
        }
    }

    static func performRefreshShutdown(
        serverFD: Int32,
        incomingFD: Int32,
        socketPath: String?,
        registry: ActiveClientRegistry,
        clientGroup: DispatchGroup,
        flushMainQueue: () -> Void = { DispatchQueue.main.sync {} },
        onExit: () -> Void
    ) {
        if incomingFD >= 0 {
            Darwin.close(incomingFD)
        }
        if serverFD >= 0 {
            Darwin.close(serverFD)
        }
        if let socketPath, !socketPath.isEmpty {
            unlink(socketPath)
        }
        _ = registry.stopAndRevokeAll()
        clientGroup.wait()
        flushMainQueue()
        onExit()
    }

    private static func startConsoleUserMonitor(
        registry: ActiveClientRegistry,
        queue: DispatchQueue
    ) -> SCDynamicStore? {
        var context = SCDynamicStoreContext(
            version: 0,
            info: Unmanaged.passUnretained(registry).toOpaque(),
            retain: { ptr in
                UnsafeRawPointer(Unmanaged<ActiveClientRegistry>.fromOpaque(ptr).retain().toOpaque())
            },
            release: { ptr in
                Unmanaged<ActiveClientRegistry>.fromOpaque(ptr).release()
            },
            copyDescription: nil
        )
        guard let store = SCDynamicStoreCreate(
            nil,
            "com.reddawn.tailremote.daemon.console-monitor" as CFString,
            { store, _, info in
                guard let info else { return }
                let registry = Unmanaged<ActiveClientRegistry>.fromOpaque(info).takeUnretainedValue()
                registry.revokeUnauthorized { uid in
                    PrivilegedInputDaemon.isPeerCurrentlyAuthorized(uid, store: store)
                }
            },
            &context
        ) else {
            return nil
        }
        let keys = ["State:/Users/ConsoleUser" as CFString] as CFArray
        guard SCDynamicStoreSetNotificationKeys(store, keys, nil),
              SCDynamicStoreSetDispatchQueue(store, queue) else {
            return nil
        }
        return store
    }

    static func run() -> Never {
        signal(SIGPIPE, SIG_IGN)
        let executablePath = Bundle.main.executablePath ?? CommandLine.arguments.first ?? ""
        let startupIdentity = BinaryIdentity.capture(atPath: executablePath)
        _ = trustedPeerRequirement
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
        let monitorQueue = DispatchQueue(label: "com.reddawn.tailremote.daemon.console-monitor", qos: .userInteractive)
        let clientQueue = DispatchQueue(label: "com.reddawn.tailremote.daemon.client", qos: .userInteractive, attributes: .concurrent)
        let clientRegistry = ActiveClientRegistry()
        let clientGroup = DispatchGroup()
        let consoleMonitor = startConsoleUserMonitor(registry: clientRegistry, queue: monitorQueue)

        let refreshGate = RefreshGate()
        let refreshIfBinaryReplaced: @Sendable (Int32) -> Bool = { incomingFD in
            guard let startupIdentity else { return false }
            guard isBinaryReplaced(startup: startupIdentity, executablePath: executablePath) else {
                return false
            }
            let shouldExit = refreshGate.tryTrigger()
            if shouldExit {
                NSLog("TailRemote daemon: executable replaced on disk, exiting for respawn")
                performRefreshShutdown(
                    serverFD: serverFD,
                    incomingFD: incomingFD,
                    socketPath: path,
                    registry: clientRegistry,
                    clientGroup: clientGroup,
                    onExit: { exit(0) }
                )
            } else if incomingFD >= 0 {
                Darwin.close(incomingFD)
            }
            return true
        }

        let refreshTimer = DispatchSource.makeTimerSource(queue: monitorQueue)
        refreshTimer.schedule(deadline: .now() + .seconds(5), repeating: .seconds(5), leeway: .seconds(1))
        refreshTimer.setEventHandler {
            _ = refreshIfBinaryReplaced(-1)
        }
        refreshTimer.resume()

        acceptQueue.async {
            while true {
                let clientFD = Darwin.accept(serverFD, nil, nil)
                if clientFD < 0 {
                    if errno == EBADF || errno == EINVAL { return }
                    continue
                }
                if refreshIfBinaryReplaced(clientFD) {
                    return
                }
                guard let peerUID = authenticatedTailRemotePeerUID(clientFD) else {
                    Darwin.close(clientFD)
                    continue
                }
                clientGroup.enter()
                clientQueue.async {
                    defer { clientGroup.leave() }
                    handleClient(clientFD, peerUID: peerUID, registry: clientRegistry)
                }
            }
        }
        withExtendedLifetime((consoleMonitor, refreshTimer)) {
            RunLoop.main.run()
        }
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

    static func isAuthorizedPeerUID(_ peerUID: uid_t, consoleUID: uid_t, hasConsoleUser: Bool) -> Bool {
        tr_priv_ipc_uid_authorized(peerUID, consoleUID, hasConsoleUser)
    }

    private static func isPeerCurrentlyAuthorized(_ peerUID: uid_t, store: SCDynamicStore? = nil) -> Bool {
        if peerUID == 0 {
            return true
        }
        var consoleUID: uid_t = 0
        let consoleUser = SCDynamicStoreCopyConsoleUser(store, &consoleUID, nil) as String?
        let hasConsoleUser = consoleUser.map { !$0.isEmpty && $0 != "loginwindow" } ?? false
        return isAuthorizedPeerUID(peerUID, consoleUID: consoleUID, hasConsoleUser: hasConsoleUser)
    }

    /// Ensures only a validly signed TailRemote process for root or the active console user can submit HID events.
    private static func authenticatedTailRemotePeerUID(_ fd: Int32) -> uid_t? {
        guard let requirement = trustedPeerRequirement else { return nil }
        var token = audit_token_t()
        var len = socklen_t(MemoryLayout<audit_token_t>.size)
        guard getsockopt(fd, SOL_LOCAL, LOCAL_PEERTOKEN, &token, &len) == 0,
              len == socklen_t(MemoryLayout<audit_token_t>.size) else { return nil }
        var peerUID: uid_t = 0
        var peerGID: gid_t = 0
        guard getpeereid(fd, &peerUID, &peerGID) == 0,
              peerUID == uid_t(token.val.1) else { return nil }
        guard isPeerCurrentlyAuthorized(peerUID) else {
            return nil
        }
        let tokenData = withUnsafeBytes(of: &token) { Data($0) }
        var peerCode: SecCode?
        let attrs = [kSecGuestAttributeAudit: tokenData] as CFDictionary
        guard SecCodeCopyGuestWithAttributes(nil, attrs, [], &peerCode) == errSecSuccess,
              let peerCode else { return nil }
        guard SecCodeCheckValidity(peerCode, [], requirement) == errSecSuccess else { return nil }
        return peerUID
    }

    private static func handleClient(_ fd: Int32, peerUID: uid_t, registry: ActiveClientRegistry) {
        let store = peerUID == 0
            ? nil
            : SCDynamicStoreCreate(nil, "com.reddawn.tailremote.daemon" as CFString, nil, nil)
        var sessions: [String: PlatformInputSession] = [:]
        processClientStream(
            fd: fd,
            peerUID: peerUID,
            registry: registry,
            isAuthorized: { uid in
                isPeerCurrentlyAuthorized(uid, store: store)
            },
            onRelease: { sessionKey in
                DispatchQueue.main.sync {
                    if let session = sessions.removeValue(forKey: sessionKey) {
                        session.releaseHeld()
                    }
                }
            },
            onDispatch: { sessionKey, displayID, payloadData in
                DispatchQueue.main.sync {
                    PlatformPower.wakeDisplay(minInterval: 1.0)
                    dispatchSessionFrame(
                        sessions: &sessions,
                        sessionKey: sessionKey,
                        displayID: displayID,
                        payloadData: payloadData
                    )
                }
            },
            onReleaseAll: {
                DispatchQueue.main.sync {
                    for session in sessions.values { session.releaseHeld() }
                    sessions.removeAll()
                }
            }
        )
    }

    static func dispatchSessionFrame(
        sessions: inout [String: PlatformInputSession],
        sessionKey: String,
        displayID: CGDirectDisplayID,
        payloadData: Data,
        makeSession: (CGDirectDisplayID) -> PlatformInputSession = { PlatformInputSession(display: $0) }
    ) {
        let session: PlatformInputSession
        if let existing = sessions[sessionKey] {
            existing.setDisplay(displayID)
            session = existing
        } else {
            let created = makeSession(displayID)
            sessions[sessionKey] = created
            session = created
        }
        session.handleDirect(payloadData)
    }

    static func processClientStream(
        fd: Int32,
        peerUID: uid_t,
        registry: ActiveClientRegistry? = nil,
        isAuthorized: (uid_t) -> Bool,
        onRelease: (String) -> Void,
        onDispatch: (String, CGDirectDisplayID, Data) -> Void,
        onReleaseAll: () -> Void
    ) {
        let activeRegistry = registry ?? ActiveClientRegistry()
        guard let token = activeRegistry.register(fd: fd, peerUID: peerUID, isAuthorized: isAuthorized) else {
            onReleaseAll()
            Darwin.close(fd)
            return
        }
        defer {
            _ = activeRegistry.finish(token)
            Darwin.close(fd)
        }

        let maxFrameLen = Int(TR_PRIV_IPC_MAX_FRAME_LEN)
        var rx = tr_priv_ipc_rx_t()
        tr_priv_ipc_rx_init(&rx)
        var bodyBuf = [UInt8](repeating: 0, count: maxFrameLen)
        var chunk = [UInt8](repeating: 0, count: 4096)
        var active = true

        while active && activeRegistry.isActive(token) {
            let n = Darwin.read(fd, &chunk, chunk.count)
            if n < 0 {
                if errno == EINTR { continue }
                break
            }
            if n == 0 {
                break
            }
            var offset = 0
            while offset < n {
                var consumed = 0
                var msg = tr_priv_ipc_msg_t()
                let status = chunk.withUnsafeBufferPointer { chunkPtr in
                    bodyBuf.withUnsafeMutableBufferPointer { bodyPtr in
                        tr_priv_ipc_rx_next(
                            &rx,
                            bodyPtr.baseAddress,
                            UInt32(maxFrameLen),
                            chunkPtr.baseAddress!.advanced(by: offset),
                            n - offset,
                            &consumed,
                            &msg
                        )
                    }
                }
                offset += consumed
                if status == TR_PRIV_IPC_RX_NEED_MORE {
                    break
                }
                guard status == TR_PRIV_IPC_RX_FRAME,
                      activeRegistry.authorizeFrame(
                          token,
                          peerUID: peerUID,
                          opcode: msg.opcode,
                          isAuthorized: isAuthorized
                      ) else {
                    active = false
                    break
                }
                let sessStart = Int(msg.session_off)
                let sessEnd = sessStart + Int(msg.session_len)
                guard let sessionKey = String(bytes: bodyBuf[sessStart ..< sessEnd], encoding: .utf8),
                      !sessionKey.isEmpty else {
                    active = false
                    break
                }
                if msg.opcode == UInt8(TR_PRIV_IPC_OP_RELEASE) {
                    onRelease(sessionKey)
                } else if msg.opcode == UInt8(TR_PRIV_IPC_OP_FORWARD) {
                    let payStart = Int(msg.payload_off)
                    let payEnd = payStart + Int(msg.payload_len)
                    let payloadData = Data(bodyBuf[payStart ..< payEnd])
                    guard BinaryInputFrame.decode(payloadData) != nil else {
                        active = false
                        break
                    }
                    onDispatch(sessionKey, CGDirectDisplayID(msg.display_id), payloadData)
                } else {
                    active = false
                    break
                }
            }
        }
        onReleaseAll()
    }
}
