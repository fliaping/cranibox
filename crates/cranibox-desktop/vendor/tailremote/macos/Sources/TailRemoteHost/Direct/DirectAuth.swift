import CryptoKit
import Foundation
import os

enum DirectSecret {
    static func generate() -> String {
        var bytes = [UInt8](repeating: 0, count: 32)
        arc4random_buf(&bytes, bytes.count)
        return bytes.map { String(format: "%02x", $0) }.joined()
    }

    static func hash(_ value: String) -> String {
        Data(SHA256.hash(data: Data(value.utf8))).base64EncodedString()
    }
}

final class DirectAuthorization: Sendable {
    let id = UUID()
    let credentialID: String?
    let once: Bool
    let secure: Bool
    private struct State {
        var active = true
        var sessionID: String?
    }
    private let state = OSAllocatedUnfairLock(initialState: State())

    init(credentialID: String? = nil, once: Bool = false, secure: Bool = false) {
        self.credentialID = credentialID
        self.once = once
        self.secure = secure
    }

    var active: Bool { state.withLock { $0.active } }
    func invalidate() { state.withLock { $0.active = false } }

    func bind(_ sessionID: String) throws {
        try state.withLock {
            guard $0.active else { throw PlatformError("Direct access expired.", status: 401) }
            guard once else { return }
            guard $0.sessionID == nil else { throw PlatformError("Already connected.", status: 403) }
            $0.sessionID = sessionID
        }
    }

    func end(_ sessionID: String) {
        if once { state.withLock { if $0.sessionID == sessionID { $0.active = false } } }
    }
}

struct DirectCredentials: Sendable {
    let settings: URL

    private var rows: [[String: String]] {
        SettingsStore.readDictionary(from: settings)["directCredentials"] as? [[String: String]] ?? []
    }

    var devices: [[String: String]] {
        rows.map { row in row.filter { ["id", "name", "platform", "createdAt"].contains($0.key) } }
    }

    func trust(_ peer: PairPeer, secret: String, browserHash: String?) throws -> String {
        let id = UUID().uuidString.lowercased()
        var row = ["id": id, "name": peer.name, "platform": peer.platform,
                   "createdAt": ISO8601DateFormatter().string(from: Date()), "hash": DirectSecret.hash(secret)]
        row["browserHash"] = browserHash
        try SettingsStore.update(at: settings) { root in
            var devices = root["directCredentials"] as? [[String: String]] ?? []
            devices.append(row)
            root["directCredentials"] = devices
        }
        return id
    }

    func matches(id: String, secret: String) -> Bool {
        guard let hash = rows.first(where: { $0["id"] == id })?["hash"] else { return false }
        return DirectNetworkConfig.constantTimeEqual(hash, DirectSecret.hash(secret))
    }

    func browserID(_ hash: String) -> String? {
        rows.first { $0["browserHash"] == hash }?["id"]
    }

    func revoke(_ id: String) throws {
        var found = false
        try SettingsStore.update(at: settings) { root in
            var devices = root["directCredentials"] as? [[String: String]] ?? []
            if let index = devices.firstIndex(where: { $0["id"] == id }) {
                devices.remove(at: index)
                root["directCredentials"] = devices
                found = true
            }
        }
        if !found { throw PlatformError("Unknown device.", status: 404) }
    }
}

struct PairPeer: Sendable {
    let name: String
    let platform: String
    let ip: String

    init(_ body: [String: Any], ip: String) throws {
        func clean(_ key: String, limit: Int) throws -> String {
            guard let raw = body[key] as? String else { throw PlatformError("Missing \(key).", status: 400) }
            let safe = raw.unicodeScalars.filter {
                !CharacterSet.controlCharacters.contains($0) && !CharacterSet.newlines.contains($0)
            }
            let text = String(safe.prefix(limit)).trimmingCharacters(in: .whitespaces)
            guard !text.isEmpty else { throw PlatformError("Missing \(key).", status: 400) }
            return text
        }
        name = try clean("name", limit: 64)
        platform = try clean("platform", limit: 32)
        self.ip = ip
    }
}

enum PairChoice: Sendable { case persistent, once, deny, unavailable }

struct PairPrompt: Sendable {
    let available: @Sendable () -> Bool
    let show: @MainActor @Sendable (PairPeer) async -> PairChoice
}

struct PairRequest {
    let peer: PairPeer
    let secure: Bool
    let deadline: ContinuousClock.Instant
    var choice: PairChoice?
    var lastPoll: ContinuousClock.Instant?
}

final class DirectDenyList: Sendable {
    static let process = DirectDenyList()
    private let ips = OSAllocatedUnfairLock(initialState: Set<String>())

    func contains(_ ip: String) -> Bool { ips.withLock { $0.contains(ip) } }
    func insert(_ ip: String) { _ = ips.withLock { $0.insert(ip) } }
}

struct DirectAuth {
    var sessions: [String: DirectAuthorization] = [:]
    var requests: [String: PairRequest] = [:]
    var promptTask: Task<Void, Never>?
    let denied: DirectDenyList
    var lastRequest: [String: ContinuousClock.Instant] = [:]

    mutating func reset() {
        promptTask?.cancel()
        promptTask = nil
        requests.removeAll()
        for grant in sessions.values { grant.invalidate() }
        sessions.removeAll()
    }

    mutating func revoke(_ id: String) {
        for (hash, grant) in sessions where grant.credentialID == id {
            grant.invalidate()
            sessions[hash] = nil
        }
    }

    mutating func issue(_ grant: DirectAuthorization, token: String = DirectSecret.generate()) -> String {
        sessions = sessions.filter { $0.value.active }
        sessions[DirectSecret.hash(token)] = grant
        return "tr_sess=\(token); Path=/; HttpOnly; SameSite=Strict" + (grant.secure ? "; Secure" : "")
    }
}
