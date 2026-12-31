import CTailRTC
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

    static let maxClipboardFileRecords = Int(TR_WIRE_MAX_CLIPBOARD_FILES)

    private static func encodeControl(_ ctrl: inout tr_wire_control_t, capacity: Int) -> Data? {
        var data = Data(count: max(1, capacity))
        var written = 0
        let ok = data.withUnsafeMutableBytes { raw -> Bool in
            guard let dst = raw.baseAddress?.assumingMemoryBound(to: UInt8.self) else { return false }
            return tr_wire_encode_control(&ctrl, dst, capacity, &written)
        }
        guard ok else { return nil }
        data.removeSubrange(written..<data.count)
        return data
    }

    static func encodeCursorEmbedded(_ embedded: Bool) -> Data {
        var out: (UInt8, UInt8) = (0, 0)
        return withUnsafeMutableBytes(of: &out) { raw in
            guard let dst = raw.bindMemory(to: UInt8.self).baseAddress else { return Data() }
            let len = tr_wire_encode_cursor_embedded(embedded, dst)
            return Data(bytes: dst, count: len)
        }
    }

    static func encodeCursorShape(_ shape: String) -> Data {
        let bytes = Array(shape.utf8.prefix(Int(UInt8.max)))
        var data = Data(count: 2 + bytes.count)
        let written = bytes.withUnsafeBufferPointer { src in
            data.withUnsafeMutableBytes { dst -> Int in
                guard let dstPtr = dst.baseAddress?.assumingMemoryBound(to: UInt8.self) else { return 0 }
                return tr_wire_encode_cursor_shape(src.baseAddress, bytes.count, dstPtr, 2 + bytes.count)
            }
        }
        data.removeSubrange(written..<data.count)
        return data
    }

    static func encodeClipboardText(_ text: String) -> Data {
        let bytes = Array(text.utf8)
        return bytes.withUnsafeBufferPointer { src in
            var ctrl = tr_wire_control_t()
            ctrl.op = UInt8(TR_WIRE_OP_CLIPBOARD_TEXT)
            ctrl.u.clipboard_text.fetch = false
            ctrl.u.clipboard_text.len = UInt32(bytes.count)
            ctrl.u.clipboard_text.utf8 = src.baseAddress
            return encodeControl(&ctrl, capacity: 6 + bytes.count) ?? Data()
        }
    }

    static func encodeClipboardTextFetch() -> Data {
        var ctrl = tr_wire_control_t()
        ctrl.op = UInt8(TR_WIRE_OP_CLIPBOARD_TEXT)
        ctrl.u.clipboard_text.fetch = true
        return encodeControl(&ctrl, capacity: 6) ?? Data()
    }

    static func encodeClipboardFiles(_ files: [ClipboardFileRecord]) -> Data? {
        var tokenBlob: [UInt8] = []
        var nameBlob: [UInt8] = []
        var entries: [(size: UInt64, tokOff: Int, tokLen: UInt16, nameOff: Int, nameLen: UInt16)] = []
        entries.reserveCapacity(min(files.count, maxClipboardFileRecords))
        var totalBytes = 3
        for file in files {
            if entries.count >= maxClipboardFileRecords { break }
            let tokenBytes = Array(file.token.utf8)
            let nameBytes = Array(file.name.utf8)
            guard tokenBytes.count <= Int(UInt16.max), nameBytes.count <= Int(UInt16.max) else { continue }
            let tokOff = tokenBlob.count
            tokenBlob.append(contentsOf: tokenBytes)
            let nameOff = nameBlob.count
            nameBlob.append(contentsOf: nameBytes)
            entries.append((file.size, tokOff, UInt16(tokenBytes.count), nameOff, UInt16(nameBytes.count)))
            totalBytes += 12 + tokenBytes.count + nameBytes.count
        }
        guard !entries.isEmpty else { return nil }
        return tokenBlob.withUnsafeBufferPointer { tokBuf in
            nameBlob.withUnsafeBufferPointer { nameBuf in
                var ctrl = tr_wire_control_t()
                ctrl.op = UInt8(TR_WIRE_OP_CLIPBOARD_FILE)
                ctrl.u.clipboard_file.count = UInt16(entries.count)
                withUnsafeMutablePointer(to: &ctrl.u.clipboard_file.files) { tuplePtr in
                    let recs = UnsafeMutableRawPointer(tuplePtr).assumingMemoryBound(to: tr_wire_clip_file_t.self)
                    for (idx, item) in entries.enumerated() {
                        recs[idx].size = item.size
                        recs[idx].token_len = item.tokLen
                        recs[idx].token = item.tokLen > 0 ? tokBuf.baseAddress?.advanced(by: item.tokOff) : nil
                        recs[idx].name_len = item.nameLen
                        recs[idx].name = item.nameLen > 0 ? nameBuf.baseAddress?.advanced(by: item.nameOff) : nil
                    }
                }
                return encodeControl(&ctrl, capacity: totalBytes)
            }
        }
    }

    static func encodeSASResult(_ ok: Bool) -> Data {
        var out: (UInt8, UInt8) = (0, 0)
        return withUnsafeMutableBytes(of: &out) { raw in
            guard let dst = raw.bindMemory(to: UInt8.self).baseAddress else { return Data() }
            let len = tr_wire_encode_sas_result(ok, dst)
            return Data(bytes: dst, count: len)
        }
    }

    static func encodeClipboardRich() -> Data {
        var out: (UInt8, UInt8) = (0, 0)
        return withUnsafeMutableBytes(of: &out) { raw in
            guard let dst = raw.bindMemory(to: UInt8.self).baseAddress else { return Data() }
            let len = tr_wire_encode_clipboard_rich(false, dst)
            return Data(bytes: dst, count: len)
        }
    }

    private static func appendUInt16LE(_ v: UInt16, to data: inout Data) {
        data.append(UInt8(v & 0xFF))
        data.append(UInt8((v >> 8) & 0xFF))
    }

    private static func appendUInt64LE(_ v: UInt64, to data: inout Data) {
        for shift in stride(from: 0, to: 64, by: 8) {
            data.append(UInt8((v >> shift) & 0xFF))
        }
    }

    private static func readUInt16LE(_ ptr: UnsafePointer<UInt8>, at offset: Int) -> UInt16 {
        UInt16(ptr[offset]) | (UInt16(ptr[offset + 1]) << 8)
    }

    private static func readUInt64LE(_ ptr: UnsafePointer<UInt8>, at offset: Int) -> UInt64 {
        var out: UInt64 = 0
        for i in 0..<8 {
            out |= UInt64(ptr[offset + i]) << (i * 8)
        }
        return out
    }

    // [CraniBox] Keep opcode 0x16 for native clipboard image transfer (CraniBox owns updates).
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

    private static func decodeUTF8(_ ptr: UnsafePointer<UInt8>?, count: Int) -> String? {
        if count == 0 { return "" }
        guard let ptr else { return nil }
        return String(bytes: UnsafeBufferPointer(start: ptr, count: count), encoding: .utf8)
    }

    static func decode(_ data: Data) -> BinaryControlFrame? {
        guard !data.isEmpty else { return nil }
        return data.withUnsafeBytes { raw -> BinaryControlFrame? in
            guard let base = raw.baseAddress?.assumingMemoryBound(to: UInt8.self) else { return nil }
            let count = raw.count
            // [CraniBox] Decode opcode 0x16 as clipboardImage before tr_wire_parse_control.
            if base[0] == 0x16 {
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
            }
            var ctrl = tr_wire_control_t()
            guard tr_wire_parse_control(base, count, &ctrl) else { return nil }
            switch Int(ctrl.op) {
            case TR_WIRE_OP_CURSOR_EMBEDDED:
                return .cursorEmbedded(ctrl.u.cursor_embedded)
            case TR_WIRE_OP_CURSOR_SHAPE:
                guard let shape = decodeUTF8(ctrl.u.cursor_shape.utf8, count: Int(ctrl.u.cursor_shape.len)) else {
                    return nil
                }
                return .cursorShape(shape)
            case TR_WIRE_OP_CLIPBOARD_TEXT:
                if ctrl.u.clipboard_text.fetch {
                    return .clipboardText(fetch: true, text: "")
                }
                guard let text = decodeUTF8(ctrl.u.clipboard_text.utf8, count: Int(ctrl.u.clipboard_text.len)) else {
                    return nil
                }
                return .clipboardText(fetch: false, text: text)
            case TR_WIRE_OP_CLIPBOARD_FILE:
                let count = Int(ctrl.u.clipboard_file.count)
                var files: [ClipboardFileRecord] = []
                files.reserveCapacity(count)
                let ok = withUnsafePointer(to: &ctrl.u.clipboard_file.files) { tuplePtr -> Bool in
                    let recs = UnsafeRawPointer(tuplePtr).assumingMemoryBound(to: tr_wire_clip_file_t.self)
                    for idx in 0..<count {
                        let rec = recs[idx]
                        guard let token = decodeUTF8(rec.token, count: Int(rec.token_len)),
                              let name = decodeUTF8(rec.name, count: Int(rec.name_len)) else {
                            return false
                        }
                        files.append(ClipboardFileRecord(size: rec.size, token: token, name: name))
                    }
                    return true
                }
                return ok && !files.isEmpty ? .clipboardFile(files) : nil
            case TR_WIRE_OP_SAS_RESULT:
                return .sasResult(ctrl.u.sas_ok)
            case TR_WIRE_OP_CLIPBOARD_RICH:
                return .clipboardRich
            default:
                return nil
            }
        }
    }
}
