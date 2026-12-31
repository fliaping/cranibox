import AppKit
import IOKit

@HostActor
final class HostController {
    static var localDeviceID: String? { SettingsStore.localDeviceID }
    static let localDeviceType: String = {
        let battery = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("AppleSmartBattery"))
        if battery != IO_OBJECT_NULL {
            IOObjectRelease(battery)
            return "laptop"
        }
        return "desktop"
    }()
    let displays: PlatformDisplays
    let transfer = PlatformTransfer()
    let dropProbe = DropTargetProbe()
    var nativeFileDrag = NativeFileDrag()

    let directDenyList: DirectDenyList

    init(displays: PlatformDisplays? = nil, directDenyList: DirectDenyList = .process) {
        self.directDenyList = directDenyList
        self.displays = displays ?? PlatformDisplays()
    }
    lazy var pasteAtAction: @HostActor (_ normX: Double, _ normY: Double, _ displayID: CGDirectDisplayID) async -> Bool = { [weak self] normX, normY, displayID in
        guard let self else { return false }
        return await self.dropProbe.pasteAt(normX: normX, normY: normY, displayID: displayID)
    }
    var deviceName: String { Host.current().localizedName ?? "Mac" }
    var access: TSAccess?
    private(set) var retainsRemoteOrigin = false

    func applyTailnetResult(_ result: Result<TSAccess, Error>, server: HostHTTPServer) async {
        switch result {
        case .success(let access):
            await server.setRemoteURL(access.url)
            retainsRemoteOrigin = true
            self.access = access
            networkError = access.online ? nil : TSAccess.AccessError.reconnecting.errorDescription
        case .failure(let error):
            if TSAccess.preservesRemoteOriginOnError(error) {
                await server.markRemoteUnavailable()
            } else {
                await server.setRemoteURL(nil)
                retainsRemoteOrigin = false
            }
            access = nil
            networkError = error.localizedDescription
        }
    }

    var peersDiscoverer: (@Sendable ([TSAccess.Node], Bool) async throws -> [[String: Any]])?
    var networkError: String?
    var displayError: String?
    var directConfig: DirectNetworkConfig = SettingsStore.loadDirectNetwork()
    private var directListening = false
    var directError: String?
    var onDirectConfigChanged: ((DirectNetworkConfig, @escaping @HostActor (Error?) -> Void) -> Void)?
    var onDirectEnabledChanged: ((Bool) -> Void)?
    private var directUpdating = false
    private var directWaiters: [@HostActor () -> Void] = []
    var restoreTask: Task<Void, Never>?
    private var restoreTaskID: UInt64 = 0
    var displayRestoreDelay: Duration = .seconds(3)
    var privacyScreenDefaultEnabled: Bool = true
    var privacyLockOnDisconnect: Bool = true
    private var privacyUserDisabledInSession: Bool = false
    var extendSessionActive: Bool = false
    private var privacyStatusReason: String = "none"
    private var hadActiveRemoteSession: Bool = false
    private var disconnectLockTask: Task<Void, Never>?
    private var disconnectLockTaskID: UInt64 = 0
    lazy var media: MediaEngine = {
        let engine = MediaEngine()
        engine.onAllSessionsClosed = { [weak self] in
            self?.scheduleDisplayRestore()
            self?.scheduleDisconnectLockAndCleanup()
        }
        engine.onSessionCountChanged = { [weak self] count in
            if count > 0 {
                self?.hadActiveRemoteSession = true
                self?.cancelDisplayRestore()
                self?.cancelDisconnectLock()
            } else if self?.hadActiveRemoteSession == true {
                self?.scheduleDisconnectLockAndCleanup()
            }
            self?.transfer.setWatching(count > 0)
        }
        transfer.onClipboardEvent = { [weak engine] frame in
            engine?.broadcastBinary(frame)
        }
        return engine
    }()

    private func cancelDisconnectLock() {
        disconnectLockTask?.cancel()
        disconnectLockTask = nil
    }

    private func scheduleDisconnectLockAndCleanup() {
        guard hadActiveRemoteSession else { return }
        disconnectLockTask?.cancel()
        disconnectLockTaskID &+= 1
        let id = disconnectLockTaskID
        let delay = displayRestoreDelay
        disconnectLockTask = Task { @HostActor [weak self] in
            defer {
                if self?.disconnectLockTaskID == id { self?.disconnectLockTask = nil }
            }
            try? await Task.sleep(for: delay)
            guard let self, !Task.isCancelled, self.disconnectLockTaskID == id, self.media.sessionCount == 0 else {
                return
            }
            self.hadActiveRemoteSession = false
            self.privacyUserDisabledInSession = false
            let wasExtend = self.extendSessionActive
            self.extendSessionActive = false
            let shouldLock = self.privacyLockOnDisconnect && self.privacyStatusReason != "local_exit" && !wasExtend
            if shouldLock {
                await PrivacyScreen.shared.lockAndDisableOnDisconnect()
                self.privacyStatusReason = "session_end"
                await self.media.refreshAllContentFilters()
            } else if PrivacyScreen.shared.currentEnabled() {
                try? await self.setPrivacyScreen(false, reason: "session_end")
            }
        }
    }

    func privacyScreenEnabled() -> Bool {
        PrivacyScreen.shared.currentEnabled()
    }

    func privacyScreenReason() -> String {
        privacyStatusReason
    }

    func syncPrivacyVirtualDisplay() {
        ensurePrivacyScreenHandlers()
        PrivacyScreen.shared.setExcludedDisplayID(displays.resolve("virtual"))
    }

    private func ensurePrivacyScreenHandlers() {
        PrivacyScreen.shared.setExternalDisableHandler { [weak self] in
            Task { @HostActor [weak self] in
                guard let self else { return }
                self.privacyUserDisabledInSession = true
                self.privacyStatusReason = "local_exit"
                await self.media.refreshAllContentFilters()
            }
        }
        PrivacyScreen.shared.setWindowsChangedHandler { [weak self] in
            Task { @HostActor [weak self] in
                guard let self else { return }
                try? await Task.sleep(for: .milliseconds(60))
                await self.media.refreshAllContentFilters()
                if PrivacyScreen.shared.currentEnabled() {
                    try? await Task.sleep(for: .milliseconds(250))
                    await self.media.refreshAllContentFilters()
                }
            }
        }
    }

    func shouldAutoEnablePrivacyScreen() -> Bool {
        privacyScreenDefaultEnabled
            && !privacyUserDisabledInSession
            && !PrivacyScreen.shared.withinLocalExitGrace(seconds: 60.0)
    }

    func setPrivacyScreen(_ enabled: Bool, reason: String = "remote") async throws {
        syncPrivacyVirtualDisplay()
        try await PrivacyScreen.shared.setEnabled(enabled)
        privacyStatusReason = reason
        if reason == "remote" {
            if enabled {
                privacyUserDisabledInSession = false
                PrivacyScreen.shared.clearLocalExitGrace()
            } else {
                privacyUserDisabledInSession = true
            }
        }
        if enabled {
            // Let WindowServer publish the curtain window IDs before updating SCContentFilter.
            try? await Task.sleep(for: .milliseconds(60))
        }
        await media.refreshAllContentFilters()
        if enabled {
            Task { @HostActor [weak self] in
                try? await Task.sleep(for: .milliseconds(250))
                guard let self, PrivacyScreen.shared.currentEnabled() else { return }
                await self.media.refreshAllContentFilters()
            }
        }
    }

    private func cancelDisplayRestore() {
        restoreTask?.cancel()
    }

    func waitForCancelledDisplayRestore() async {
        while let task = restoreTask {
            task.cancel()
            await task.value
        }
    }

    func scheduleDisplayRestore() {
        let previous = restoreTask
        previous?.cancel()
        restoreTaskID &+= 1
        let id = restoreTaskID
        let delay = displayRestoreDelay
        restoreTask = Task { @HostActor [weak self] in
            defer {
                if self?.restoreTaskID == id { self?.restoreTask = nil }
            }
            if let previous { await previous.value }
            try? await Task.sleep(for: delay)
            guard let self, !Task.isCancelled, self.restoreTaskID == id, self.media.sessionCount == 0 else { return }
            await self.displays.restoreMatchedModes()
        }
    }

    @inline(never)
    private func buildNextDirectConfig(enabled: Bool?, port: UInt16?, rotateToken: Bool) throws -> DirectNetworkConfig {
        var next = directConfig
        if let enabled { next.enabled = enabled }
        if let port {
            guard DirectNetworkConfig.isValidPort(port) else {
                throw PlatformError("Direct port must be between 1024 and 65535 (excluding 7443 and 17581).", status: 400)
            }
            next.port = port
        }
        if rotateToken || (next.enabled && !DirectNetworkConfig.isShortToken(next.token)) {
            next.token = DirectNetworkConfig.generateToken()
        }
        return next
    }

    func updateDirect(
        enabled: Bool? = nil,
        port: UInt16? = nil,
        rotateToken: Bool = false,
        completion: @escaping @HostActor (Result<DirectNetworkConfig, Error>) -> Void
    ) {
        if directUpdating {
            directWaiters.append { [weak self] in
                guard let self else {
                    completion(.failure(PlatformError("Host unavailable.", status: 500)))
                    return
                }
                self.runUpdateDirect(enabled: enabled, port: port, rotateToken: rotateToken, completion: completion)
            }
            return
        }
        directUpdating = true
        runUpdateDirect(enabled: enabled, port: port, rotateToken: rotateToken, completion: completion)
    }

    private func finishDirectUpdate() {
        if directWaiters.isEmpty {
            directUpdating = false
        } else {
            let next = directWaiters.removeFirst()
            next()
        }
    }

    private func runUpdateDirect(
        enabled: Bool?,
        port: UInt16?,
        rotateToken: Bool,
        completion: @escaping @HostActor (Result<DirectNetworkConfig, Error>) -> Void
    ) {
        let next: DirectNetworkConfig
        do {
            next = try buildNextDirectConfig(enabled: enabled, port: port, rotateToken: rotateToken)
        } catch {
            directError = error.localizedDescription
            finishDirectUpdate()
            completion(.failure(error))
            return
        }
        let applySave: @HostActor (Error?) -> Void = { [weak self] changeError in
            guard let self else {
                completion(.failure(changeError ?? PlatformError("Host unavailable.", status: 500)))
                return
            }
            if let changeError {
                self.directError = changeError.localizedDescription
                self.finishDirectUpdate()
                completion(.failure(changeError))
                return
            }
            do {
                try SettingsStore.saveDirectNetwork(next)
                if !next.enabled || next.token != self.directConfig.token {
                    self.media.endDirectViewers()
                }
                let wasEnabled = self.directConfig.enabled
                self.directListening = next.enabled
                self.directConfig = next
                self.directError = nil
                if next.enabled != wasEnabled {
                    self.onDirectEnabledChanged?(next.enabled)
                }
                self.finishDirectUpdate()
                completion(.success(next))
            } catch {
                let saveError = error
                let rollbackDone: @HostActor (Error?) -> Void = { [weak self] _ in
                    self?.directError = saveError.localizedDescription
                    self?.finishDirectUpdate()
                    completion(.failure(saveError))
                }
                if let onChanged = self.onDirectConfigChanged {
                    onChanged(self.directConfig, rollbackDone)
                } else {
                    rollbackDone(nil)
                }
            }
        }
        if let onChanged = onDirectConfigChanged {
            onChanged(next, applySave)
        } else {
            applySave(nil)
        }
    }

    func directStatusPayload(includeToken: Bool) -> [String: Any] {
        let ifaces = DirectNetwork.interfaces()
        let addresses = ifaces.map { iface -> [String: Any] in
            var row: [String: Any] = [
                "interface": iface.name,
                "address": iface.address,
                "label": iface.label,
                "url": DirectNetwork.baseURL(ip: iface.address, port: directConfig.port)
            ]
            if includeToken && !directConfig.token.isEmpty {
                row["shareUrl"] = DirectNetwork.shareURL(ip: iface.address, port: directConfig.port, token: directConfig.token)
                row["qrUrl"] = DirectNetwork.qrURL(ip: iface.address, port: directConfig.port, token: directConfig.token)
            }
            return row
        }
        var payload: [String: Any] = [
            "enabled": directConfig.enabled,
            "listening": directListening,
            "port": Int(directConfig.port),
            "addresses": addresses
        ]
        if let directError { payload["error"] = directError }
        if includeToken && !directConfig.token.isEmpty {
            payload["token"] = directConfig.token
            payload["urls"] = ifaces.map { DirectNetwork.shareURL(ip: $0.address, port: directConfig.port, token: directConfig.token) }
        }
        return payload
    }

    func isSameDeviceRequest(_ req: HostRequest) -> Bool {
        // Embedded Cranibox mode proxies remote peer connections over local loopback.
        // Self-connection prevention is enforced by Cranibox's own UI and peer router.
        return false
    }

    func handle(_ req: HostRequest) async -> HostResponse {
        if req.direct {
            guard let clientIP = Self.normalizeClientIP(req.clientIP), !directDenyList.contains(clientIP) else {
                return .error("Direct access denied.", status: 403)
            }
        }
        do {
            if let syncPayload = try handleSyncRoute(req) {
                return try .json(syncPayload)
            }
            let response: Any
            switch (req.method, req.path) {
            case ("GET", "/api/status"):
                let system = await PlatformStatusCache.shared.snapshot()
                let sessions = await media.sessionSummaries()
                let privacyOn = privacyScreenEnabled()
                response = buildStatusPayload(req, sessions: sessions, system: system, privacyScreen: privacyOn)
            case ("GET", "/api/privacy-screen"):
                let privacyOn = privacyScreenEnabled()
                response = [
                    "supported": true,
                    "enabled": privacyOn,
                    "defaultEnabled": privacyScreenDefaultEnabled,
                    "lockOnDisconnect": privacyLockOnDisconnect,
                    "reason": privacyScreenReason(),
                ]
            case ("POST", "/api/privacy-screen"):
                let body = try JSONObject.decode(req.body)
                if let lockOpt = try JSONObject.optBool(body, "lockOnDisconnect") {
                    privacyLockOnDisconnect = lockOpt
                }
                if let enabled = try JSONObject.optBool(body, "enabled") {
                    if enabled && media.sessionCount == 0 {
                        throw PlatformError("An active remote session is required to enable privacy screen.", status: 409)
                    }
                    try await setPrivacyScreen(enabled, reason: "remote")
                } else if body["lockOnDisconnect"] == nil {
                    throw PlatformError("Supply enabled (boolean).", status: 400)
                }
                let privacyOn = privacyScreenEnabled()
                response = [
                    "supported": true,
                    "enabled": privacyOn,
                    "defaultEnabled": privacyScreenDefaultEnabled,
                    "lockOnDisconnect": privacyLockOnDisconnect,
                    "reason": privacyScreenReason(),
                ]
            // [CraniBox] Multi-screen window scheduler endpoints.
            case ("GET", "/api/windows"):
                response = try await handleWindowsList()
            case ("POST", "/api/windows/move"):
                response = try await handleWindowsMove(req)
            case ("GET", "/api/peers"):
                guard !req.direct else { throw PlatformError("Tailnet access required.", status: 403) }
                guard let access, access.online else {
                    response = [[String: Any]]()
                    break
                }
                let forceRefresh = req.query["refresh"] == "1"
                if let peersDiscoverer {
                    response = try await peersDiscoverer(access.peers, forceRefresh)
                } else {
                    response = try await PeerDiscovery.discoverJSONPayload(
                        nodes: access.peers,
                        forceRefresh: forceRefresh
                    )
                }
            case ("POST", "/api/wake"):
                response = try await handleWake(req)
            case ("POST", "/api/direct"):
                let parsed = try parseDirectPost(req)
                _ = try await withCheckedThrowingContinuation { (cont: CheckedContinuation<DirectNetworkConfig, Error>) in
                    updateDirect(enabled: parsed.enabled, port: parsed.port, rotateToken: parsed.rotateToken) { cont.resume(with: $0) }
                }
                response = directStatusPayload(includeToken: true)
            case ("POST", "/api/offer"):
                response = try await handleOffer(req)
            case ("POST", let p) where p.hasPrefix("/api/sessions/"):
                response = try await handleSessionPost(req)
            case ("GET", let p) where p.hasPrefix("/api/sessions/") && p.hasSuffix("/stats"):
                let path = p.split(separator: "/")
                guard path.count == 4 else {
                    throw PlatformError("Session closed.", status: 404)
                }
                let sessionID = String(path[2])
                try authorizeSessionAccess(req, sessionID: sessionID)
                guard let stats = await media.stats(sessionID: sessionID) else {
                    throw PlatformError("Session closed.", status: 404)
                }
                response = stats
            case ("GET", "/api/drop-target"), ("POST", "/api/drop-target"):
                response = try await handleDropTarget(req)
            case ("POST", "/api/clipboard"):
                response = try await handleClipboardPost(req)
            case ("POST", "/api/displays"):
                response = try await handleDisplaysPost(req)
            case ("DELETE", let p) where p.hasPrefix("/api/displays/"):
                response = try await handleDisplayDelete(req)
            case ("POST", let p) where p.hasPrefix("/api/displays/") && p.hasSuffix("/move-window"):
                response = try await moveFocusedWindow(req)
            case ("POST", let p) where p.hasPrefix("/api/displays/") && p.hasSuffix("/mode"):
                response = try await handleDisplayModePost(req)
            default:
                throw PlatformError("Unknown endpoint.", status: 404)
            }
            return try .json(response)
        } catch is ReverseControlActive {
            return .error("Another device is already controlling this host.", status: 409, code: "reverse-control")
        } catch let error as PlatformError {
            return .error(error.localizedDescription, status: error.status)
        } catch {
            return .error(error.localizedDescription, status: 500)
        }
    }

    func wakeablePeersPayload(localLANs: [LANInterface], wolCacheURL: URL = SettingsStore.defaultURL) -> [[String: Any]] {
        guard !localLANs.isEmpty else { return [] }
        let cached = WakeOnLAN.loadCachedPeers(from: wolCacheURL)
        guard !cached.isEmpty else { return [] }
        let peersByID = Dictionary(uniqueKeysWithValues: (access?.peers ?? []).map { ($0.ID, $0) })
        return cached.values
            .compactMap { entry -> [String: Any]? in
                let node = peersByID[entry.id]
                guard node?.Online != true else { return nil }
                var matchedTarget: LANInterface?
                var matchedLocal: LANInterface?
                for iface in entry.lan {
                    if let local = WakeOnLAN.findMatchingLAN(interfaces: localLANs, subnet: iface.subnet, ip: iface.ip) {
                        matchedTarget = iface
                        matchedLocal = local
                        break
                    }
                }
                guard let matched = matchedTarget, let local = matchedLocal else { return nil }
                let broadcast = local.broadcast.isEmpty ? matched.broadcast : local.broadcast
                var item: [String: Any] = [
                    "id": entry.id,
                    "name": entry.name,
                    "mac": matched.mac,
                    "broadcast": broadcast,
                    "subnet": matched.subnet
                ]
                if let dt = entry.deviceType, !dt.isEmpty { item["deviceType"] = dt }
                if let rawLastSeen = node?.LastSeen, PeerDiscovery.parseRFC3339(rawLastSeen) != nil {
                    item["lastSeen"] = rawLastSeen
                }
                return item
            }
            .insertionSorted {
                let lhs = ($0["name"] as? String) ?? ""
                let rhs = ($1["name"] as? String) ?? ""
                return lhs.localizedStandardCompare(rhs) == .orderedAscending
            }
    }
}
