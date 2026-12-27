import Foundation

enum BinaryControlFrame: Equatable {
    struct ClipboardFileRecord: Equatable {
        let size: UInt64
        let token: String
        let name: String
    }

    case cursorEmbedded(Bool)
    case cursorShape(String)
    case clipboardText(fetch: Bool, text: String)
    case clipboardFile([ClipboardFileRecord])
    case clipboardImage(ClipboardFileRecord)
    case sasResult(Bool)
    case clipboardRich

    static let maxClipboardFileRecords = 32

    private static func appendUInt16LE(_ value: UInt16, to data: inout Data) {
        var le = value.littleEndian
        withUnsafeBytes(of: &le) { data.append(contentsOf: $0) }
    }

    private static func appendUInt32LE(_ value: UInt32, to data: inout Data) {
        var le = value.littleEndian
        withUnsafeBytes(of: &le) { data.append(contentsOf: $0) }
    }

    private static func appendUInt64LE(_ value: UInt64, to data: inout Data) {
        var le = value.littleEndian
        withUnsafeBytes(of: &le) { data.append(contentsOf: $0) }
    }

    private static func readUInt16LE(_ base: UnsafePointer<UInt8>, at offset: Int) -> UInt16 {
        UInt16(base[offset]) | (UInt16(base[offset + 1]) << 8)
    }

    private static func readUInt32LE(_ base: UnsafePointer<UInt8>, at offset: Int) -> UInt32 {
        UInt32(base[offset])
            | (UInt32(base[offset + 1]) << 8)
            | (UInt32(base[offset + 2]) << 16)
            | (UInt32(base[offset + 3]) << 24)
    }

    private static func readUInt64LE(_ base: UnsafePointer<UInt8>, at offset: Int) -> UInt64 {
        let lo = UInt64(readUInt32LE(base, at: offset))
        let hi = UInt64(readUInt32LE(base, at: offset + 4))
        return lo | (hi << 32)
    }

    static func encodeCursorEmbedded(_ embedded: Bool) -> Data {
        Data([0x10, embedded ? 1 : 0])
    }

    static func encodeCursorShape(_ shape: String) -> Data {
        let bytes = Array(shape.utf8.prefix(Int(UInt8.max)))
        var data = Data(capacity: 2 + bytes.count)
        data.append(0x11)
        data.append(UInt8(bytes.count))
        data.append(contentsOf: bytes)
        return data
    }

    static func encodeClipboardText(_ text: String) -> Data {
        let bytes = Array(text.utf8)
        var data = Data(capacity: 6 + bytes.count)
        data.append(0x12)
        data.append(0x00)
        appendUInt32LE(UInt32(bytes.count), to: &data)
        data.append(contentsOf: bytes)
        return data
    }

    static func encodeClipboardTextFetch() -> Data {
        Data([0x12, 0x01, 0x00, 0x00, 0x00, 0x00])
    }

    static func encodeClipboardFiles(_ files: [ClipboardFileRecord]) -> Data? {
        var encodedRecords: [(size: UInt64, token: [UInt8], name: [UInt8])] = []
        encodedRecords.reserveCapacity(min(files.count, maxClipboardFileRecords))
        for file in files {
            if encodedRecords.count >= maxClipboardFileRecords { break }
            let tokenBytes = Array(file.token.utf8)
            let nameBytes = Array(file.name.utf8)
            guard tokenBytes.count <= Int(UInt16.max), nameBytes.count <= Int(UInt16.max) else { continue }
            encodedRecords.append((file.size, tokenBytes, nameBytes))
        }
        guard !encodedRecords.isEmpty else { return nil }
        var data = Data()
        data.append(0x13)
        appendUInt16LE(UInt16(encodedRecords.count), to: &data)
        for rec in encodedRecords {
            appendUInt64LE(rec.size, to: &data)
            appendUInt16LE(UInt16(rec.token.count), to: &data)
            data.append(contentsOf: rec.token)
            appendUInt16LE(UInt16(rec.name.count), to: &data)
            data.append(contentsOf: rec.name)
        }
        return data
    }

    static func encodeSASResult(_ ok: Bool) -> Data {
        Data([0x14, ok ? 1 : 0])
    }

    static func encodeClipboardRich() -> Data {
        Data([0x15])
    }

    static func encodeClipboardImage(_ file: ClipboardFileRecord) -> Data? {
        let tokenBytes = Array(file.token.utf8)
        let nameBytes = Array(file.name.utf8)
        guard !tokenBytes.isEmpty, !nameBytes.isEmpty,
              tokenBytes.count <= Int(UInt16.max), nameBytes.count <= Int(UInt16.max) else { return nil }
        var data = Data(capacity: 13 + tokenBytes.count + nameBytes.count)
        data.append(0x16)
        appendUInt64LE(file.size, to: &data)
        appendUInt16LE(UInt16(tokenBytes.count), to: &data)
        data.append(contentsOf: tokenBytes)
        appendUInt16LE(UInt16(nameBytes.count), to: &data)
        data.append(contentsOf: nameBytes)
        return data
    }

    static func decode(_ data: Data) -> BinaryControlFrame? {
        guard !data.isEmpty else { return nil }
        return data.withUnsafeBytes { raw -> BinaryControlFrame? in
            guard let base = raw.baseAddress?.assumingMemoryBound(to: UInt8.self) else { return nil }
            let count = raw.count
            switch base[0] {
            case 0x10:
                guard count >= 2 else { return nil }
                return .cursorEmbedded(base[1] != 0)
            case 0x11:
                guard count >= 2 else { return nil }
                let slen = Int(base[1])
                guard count >= 2 + slen else { return nil }
                let buf = UnsafeBufferPointer(start: base.advanced(by: 2), count: slen)
                guard let shape = String(bytes: buf, encoding: .utf8) else { return nil }
                return .cursorShape(shape)
            case 0x12:
                guard count >= 6 else { return nil }
                let flags = base[1]
                let tlen = Int(readUInt32LE(base, at: 2))
                if (flags & 1) != 0 {
                    return .clipboardText(fetch: true, text: "")
                }
                guard count >= 6 + tlen else { return nil }
                let buf = UnsafeBufferPointer(start: base.advanced(by: 6), count: tlen)
                guard let text = String(bytes: buf, encoding: .utf8) else { return nil }
                return .clipboardText(fetch: false, text: text)
            case 0x13:
                guard count >= 3 else { return nil }
                let recordCount = min(Int(readUInt16LE(base, at: 1)), maxClipboardFileRecords)
                var off = 3
                var files: [ClipboardFileRecord] = []
                files.reserveCapacity(recordCount)
                for _ in 0..<recordCount {
                    guard off + 12 <= count else { return nil }
                    let size = readUInt64LE(base, at: off)
                    off += 8
                    let tokenLen = Int(readUInt16LE(base, at: off))
                    off += 2
                    guard off + tokenLen + 2 <= count else { return nil }
                    let tokenBuf = UnsafeBufferPointer(start: base.advanced(by: off), count: tokenLen)
                    guard let token = String(bytes: tokenBuf, encoding: .utf8) else { return nil }
                    off += tokenLen
                    let nameLen = Int(readUInt16LE(base, at: off))
                    off += 2
                    guard off + nameLen <= count else { return nil }
                    let nameBuf = UnsafeBufferPointer(start: base.advanced(by: off), count: nameLen)
                    guard let name = String(bytes: nameBuf, encoding: .utf8) else { return nil }
                    off += nameLen
                    files.append(ClipboardFileRecord(size: size, token: token, name: name))
                }
                return files.isEmpty ? nil : .clipboardFile(files)
            case 0x14:
                guard count >= 2 else { return nil }
                return .sasResult(base[1] != 0)
            case 0x15:
                return .clipboardRich
            case 0x16:
                var pos = 1
                guard pos + 10 <= count else { return nil }
                let size = readUInt64LE(base, at: pos); pos += 8
                let tokenLen = Int(readUInt16LE(base, at: pos)); pos += 2
                guard pos + tokenLen + 2 <= count else { return nil }
                guard let token = String(bytes: UnsafeBufferPointer(start: base + pos, count: tokenLen), encoding: .utf8) else {
                    return nil
                }
                pos += tokenLen
                let nameLen = Int(readUInt16LE(base, at: pos)); pos += 2
                guard pos + nameLen <= count else { return nil }
                guard let name = String(bytes: UnsafeBufferPointer(start: base + pos, count: nameLen), encoding: .utf8) else {
                    return nil
                }
                return .clipboardImage(ClipboardFileRecord(size: size, token: token, name: name))
            default:
                return nil
            }
        }
    }
}
