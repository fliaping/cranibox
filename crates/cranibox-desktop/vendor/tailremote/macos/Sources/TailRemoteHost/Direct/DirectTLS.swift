import CryptoKit
import CTailRTC
import Foundation
import Security

struct DirectIdentity: Sendable {
    let deviceID: String
    let hostKey: String
    fileprivate let key: Data
    fileprivate let certificate: Data

    static let shared = Result { try DirectIdentity(settings: SettingsStore.defaultURL) }

    init(settings: URL) throws {
        guard let deviceID = SettingsStore.loadOrCreateDeviceID(from: settings) else {
            throw CocoaError(.fileWriteUnknown)
        }
        self.deviceID = deviceID
        let url = settings.deletingLastPathComponent().appendingPathComponent("direct-identity.json")
        var record = SettingsStore.readDictionary(from: url)
        if record.isEmpty {
            let key = P256.Signing.PrivateKey()
            let cert = try Self.sign(key)
            try SettingsStore.update(at: url) { current in
                if current.isEmpty {
                    current = ["key": key.rawRepresentation.base64EncodedString(),
                               "certificate": cert.base64EncodedString()]
                }
                record = current
            }
        }
        guard let raw = record["key"] as? String, let bytes = Data(base64Encoded: raw),
              let encoded = record["certificate"] as? String, let cert = Data(base64Encoded: encoded),
              let x509 = SecCertificateCreateWithData(nil, cert as CFData),
              let pub = SecCertificateCopyKey(x509) else { throw CocoaError(.fileReadCorruptFile) }
        let signingKey = try P256.Signing.PrivateKey(rawRepresentation: bytes)
        guard SecKeyCopyExternalRepresentation(pub, nil) as Data? == signingKey.publicKey.x963Representation
        else { throw CocoaError(.fileReadCorruptFile) }
        key = signingKey.x963Representation
        certificate = cert
        hostKey = Data(SHA256.hash(data: signingKey.publicKey.derRepresentation)).base64EncodedString()
            .replacingOccurrences(of: "+", with: "-").replacingOccurrences(of: "/", with: "_")
            .replacingOccurrences(of: "=", with: "")
    }

    private static func sign(_ key: P256.Signing.PrivateKey) throws -> Data {
        func der(_ tag: UInt8, _ data: Data) -> Data {
            let n = data.count
            if n < 128 { return Data([tag, UInt8(n)]) + data }
            if n < 256 { return Data([tag, 0x81, UInt8(n)]) + data }
            return Data([tag, 0x82, UInt8(n >> 8), UInt8(truncatingIfNeeded: n)]) + data
        }
        let algorithm = Data([0x30, 10, 6, 8, 42, 134, 72, 206, 61, 4, 3, 2])
        let cn = Data([6, 3, 85, 4, 3]) + der(12, Data("TailRemote".utf8))
        let name = der(48, der(49, der(48, cn)))
        let validity = der(48, der(23, Data("200101000000Z".utf8)) + der(23, Data("491231235959Z".utf8)))
        let serial = der(2, Data([1]) + Data(SHA256.hash(data: key.publicKey.derRepresentation).prefix(15)))
        let tbs = der(48, serial + algorithm + name + validity + name + key.publicKey.derRepresentation)
        let signature = try key.signature(for: tbs).derRepresentation
        return der(48, tbs + algorithm + der(3, Data([0]) + signature))
    }
}

final class DirectTLS {
    private var context: OpaquePointer!
    private var output = Data()
    private var decoded = Data()
    enum Failure: Error { case tls }

    init(_ identity: DirectIdentity) throws {
        context = identity.key.withUnsafeBytes { key in
            identity.certificate.withUnsafeBytes { cert in
                tr_tls_new(key.bindMemory(to: UInt8.self).baseAddress, cert.bindMemory(to: UInt8.self).baseAddress,
                           cert.count, { ctx, data, count in
                    Unmanaged<DirectTLS>.fromOpaque(ctx!).takeUnretainedValue().output.append(data!, count: count)
                }, { ctx, data, count in
                    Unmanaged<DirectTLS>.fromOpaque(ctx!).takeUnretainedValue().decoded.append(data!, count: count)
                }, Unmanaged.passUnretained(self).toOpaque())
            }
        }
        guard context != nil else { throw Failure.tls }
    }

    deinit { if let context { tr_tls_free(context) } }

    func feed(_ data: Data) throws -> (Data, Data, Bool) {
        defer { decoded = Data(); output = Data() }
        let rc = data.withUnsafeBytes { tr_tls_feed(context, $0.bindMemory(to: UInt8.self).baseAddress, $0.count) }
        guard rc >= 0 else { throw Failure.tls }
        return (decoded, output, rc == 1)
    }

    func encode(_ data: Data?) throws -> Data {
        defer { output = Data() }
        let rc = data?.withUnsafeBytes { tr_tls_send(context, $0.bindMemory(to: UInt8.self).baseAddress, $0.count) }
            ?? tr_tls_close(context)
        guard rc == 0 else { throw Failure.tls }
        return output
    }
}
