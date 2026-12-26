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
// TailRemote's standalone GUI, Tailscale Serve, Wake-on-LAN, and updater are
// stripped out because Cranibox handles P2P networking, auth, and updates.

struct TSAccess {
    static let localPort: UInt16 = 0
    static let remotePort: Int = 7443

    struct Node: Sendable {
        let ID: String
        let DNSName: String
        let HostName: String
        let TailscaleIPs: [String]?
        let Online: Bool
        let LastSeen: String?
        let OS: String?

        var label: String { HostName.isEmpty ? ID : HostName }
    }

    struct Link: Sendable {
        let hostIPs: [String]
        let viewer: Node?
    }

    let url: URL = URL(string: "http://127.0.0.1")!
    let addresses: Set<String> = ["127.0.0.1"]
    let peers: [Node] = []

    func cachedLink(from clientIP: String?) throws -> Link? {
        Link(hostIPs: ["127.0.0.1"], viewer: nil)
    }

    static func link(from clientIP: String?) async throws -> Link {
        Link(hostIPs: ["127.0.0.1"], viewer: nil)
    }

    static func connectionPath(for viewerID: String) async -> String? {
        "direct"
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

struct CachedPeerLAN: Sendable {
    let id: String
    let name: String
    let deviceType: String?
    let lan: [LANInterface]
}

enum WakeOnLAN {
    static func activeLANInterfaces() -> [LANInterface] { [] }
    static func loadCachedPeers() -> [String: CachedPeerLAN] { [:] }
    static func findCachedPeer(matching query: String) -> CachedPeerLAN? { nil }
    static func resolveInterfaces(for query: String, cached: CachedPeerLAN?) -> [LANInterface] { [] }
    static func matchesSubnet(interfaces: [LANInterface], subnet: String, ip: String) -> Bool { false }
    static func normalizeMAC(_ raw: String) -> String? { nil }
    static func sendMagicPacket(mac: String, broadcast: String?) throws {
        throw PlatformError("Wake-on-LAN is disabled in embedded Cranibox mode.", status: 403)
    }
    static func wakeInterfaces(_ interfaces: [LANInterface], onlinePeers: [Any], localDeviceName: String, localLANs: [LANInterface]) async throws -> WakeResult {
        throw PlatformError("Wake-on-LAN is disabled in embedded Cranibox mode.", status: 403)
    }
}

enum PeerDiscovery {
    static func discover(recent: [String: Any], nodes: [TSAccess.Node]?) async throws -> [Any] { [] }
    static func parseRFC3339(_ value: String) -> Date? { nil }
    static func checkControlDirection(_ viewer: TSAccess.Node, switchDirection: Bool) async throws {}
}

@HostActor
final class AppUpdater {
    static let shared = AppUpdater()
    var onStateChanged: (([String: Any]) -> Void)?

    func remoteStatusPayload() -> [String: Any] {
        ["state": "idle", "available": false, "managedBy": "cranibox"]
    }

    func checkForUpdates(manual: Bool, showAlerts: Bool) async -> String? {
        nil
    }

    func installAvailableForRemote() -> Bool {
        false
    }
}
