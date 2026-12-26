import Foundation

@globalActor
actor HostActor {
    static let shared = HostActor()

    @HostActor
    static func run<T>(_ body: @HostActor () throws -> T) async rethrows -> T {
        try body()
    }
}

struct ReverseControlActive: Error {}

// Minimal headless compatibility shims for embedded Cranibox builds.
// TailRemote's standalone GUI, Tailscale Serve, Bonjour, Wake-on-LAN, and updater are
// stripped out because Cranibox handles P2P networking, auth, and updates.

final class DirectNetworkAdvertiser: @unchecked Sendable {
    func sync(remoteURL: String?, directPort: UInt16?) {}
}

enum TailscaleProxyPeer {
    static func isTrustedLoopbackProxy(clientIP: String, clientPort: UInt16, serverPort: UInt16) -> Bool {
        false
    }
}

struct TSAccess {
    static let localPort: UInt16 = 0
    static let remotePort: Int = 7443
    static func isInstalled() -> Bool { false }

    enum AccessError: LocalizedError {
        case reconnecting
        var errorDescription: String? { "Tailscale is reconnecting..." }
    }

    struct Node: Sendable {
        let ID: String
        let DNSName: String
        let HostName: String
        let TailscaleIPs: [String]?
        let Online: Bool
        let LastSeen: String?
        let OS: String?

        var label: String { HostName.isEmpty ? ID : HostName }
        var networkPath: String? { "direct" }
    }

    struct Link: Sendable {
        let hostIPs: [String]
        let viewer: Node?
    }

    let url: URL = URL(string: "http://127.0.0.1")!
    let addresses: Set<String> = ["127.0.0.1"]
    let peers: [Node] = []
    let online: Bool = false

    func cachedLink(from clientIP: String?) throws -> Link? {
        Link(hostIPs: ["127.0.0.1"], viewer: nil)
    }

    static func link(from clientIP: String?, completion: @escaping @Sendable (Result<Link, Error>) -> Void) {
        completion(.success(Link(hostIPs: ["127.0.0.1"], viewer: nil)))
    }

    static func link(from clientIP: String?) async throws -> Link {
        Link(hostIPs: ["127.0.0.1"], viewer: nil)
    }

    static func connectionPath(for viewerID: String, fallback: String? = nil) -> String? {
        fallback ?? "direct"
    }
}

struct LANInterface: Sendable {
    let ip: String
    let mac: String
    let broadcast: String
    let subnet: String
    var dictionary: [String: Any] {
        ["ip": ip, "mac": mac, "broadcast": broadcast, "subnet": subnet]
    }
}

struct WakeResult: Sendable {
    let mac: String
    let via: String
    let relayed: Bool
}

struct CachedPeerWOL: Sendable {
    let id: String
    let name: String
    let deviceType: String?
    let lan: [LANInterface]
}

enum WakeOnLAN {
    static func activeLANInterfaces() -> [LANInterface] { [] }
    static func loadCachedPeers(from url: URL = SettingsStore.defaultURL) -> [String: CachedPeerWOL] { [:] }
    static func findCachedPeer(matching query: String, from url: URL = SettingsStore.defaultURL) -> CachedPeerWOL? { nil }
    static func resolveInterfaces(for query: String, cached: CachedPeerWOL?) -> [LANInterface] { [] }
    static func matchesSubnet(interfaces: [LANInterface], subnet: String, ip: String) -> Bool { false }
    static func findMatchingLAN(interfaces: [LANInterface], subnet: String, ip: String) -> LANInterface? { nil }
    static func normalizeMAC(_ raw: String) -> String? { nil }
    static func sendMagicPacket(mac: String, broadcast: String?) throws {
        throw PlatformError("Wake-on-LAN is disabled in embedded Cranibox mode.", status: 403)
    }
    static func wakeInterfaces(_ interfaces: [LANInterface], onlinePeers: [Any], localDeviceName: String, localLANs: [LANInterface]) throws -> WakeResult {
        throw PlatformError("Wake-on-LAN is disabled in embedded Cranibox mode.", status: 403)
    }
}

enum PeerDiscovery {
    static func discover(recent: [String: Any], nodes: [TSAccess.Node]?) async throws -> [Any] { [] }
    static func discoverSync(recent: [String: Any], nodes: [TSAccess.Node]?) throws -> [Any] { [] }
    static func discoverJSONPayload(nodes: [TSAccess.Node], forceRefresh: Bool = false) async throws -> [[String: Any]] { [] }
    static func parseRFC3339(_ value: String) -> Date? { nil }
    static func checkControlDirection(_ viewer: TSAccess.Node, switchDirection: Bool, completion: @escaping @Sendable (Error?) -> Void) {
        completion(nil)
    }
}

@HostActor
final class AppUpdater {
    static let shared = AppUpdater()
    var onStateChanged: (([String: Any]) -> Void)?

    func checkIfStale() {}

    func remoteStatusPayload() -> [String: Any] {
        ["state": "idle", "available": false, "managedBy": "cranibox"]
    }

    func checkForUpdates(manual: Bool, showAlerts: Bool, completion: @escaping @Sendable (String?) -> Void) {
        completion(nil)
    }

    func installAvailableForRemote() -> Bool {
        false
    }
}
