import CTailRTC
import Darwin
import Foundation
import Network
import os

/// Dynamic congestion-aware token-bucket pacer for bulk HTTP file transfers.
/// Fast-paths to zero delay when idle or uncongested, yields bandwidth on WebRTC
/// congestion signals, and ramps back to unlimited once calm.
final class HTTPTransferPacer: @unchecked Sendable {
    static let shared = HTTPTransferPacer()

    static let initialYieldCapBytesPerSec: UInt64 = TR_PACER_INITIAL_BYTES_PER_SEC
    static let minYieldCapBytesPerSec: UInt64 = TR_PACER_MIN_BYTES_PER_SEC
    static let decreaseCooldownNs: UInt64 = TR_PACER_COOLDOWN_NS
    static let recoveryStepIntervalNs: UInt64 = TR_PACER_RECOVERY_STEP_NS
    static let maxSingleWaitNs: UInt64 = TR_PACER_MAX_WAIT_NS

    private struct State {
        var activeSessions: Int = 0
        var capBytesPerSec: UInt64 = 0
        var clock = tr_pacer_clock_t()
    }

    private let nowNs: @Sendable () -> UInt64
    private let state = OSAllocatedUnfairLock(initialState: State())

    init(nowNs: @escaping @Sendable () -> UInt64 = { DispatchTime.now().uptimeNanoseconds }) {
        self.nowNs = nowNs
    }

    var currentCapBytesPerSec: UInt64 {
        state.withLock { $0.capBytesPerSec }
    }

    func sessionStarted() {
        state.withLock { $0.activeSessions += 1 }
    }

    func sessionEnded() {
        state.withLock { s in
            if s.activeSessions > 0 {
                s.activeSessions -= 1
            }
            if s.activeSessions == 0 {
                s.capBytesPerSec = 0
                s.clock = tr_pacer_clock_t()
            }
        }
    }

    func noteCongestion() {
        let now = nowNs()
        state.withLock { s in
            guard s.activeSessions > 0 else { return }
            s.capBytesPerSec = tr_pacer_congest(&s.clock, s.capBytesPerSec, now)
        }
    }

    func reserveDeadlineNs(bytes: Int) -> UInt64 {
        guard bytes > 0 else { return 0 }
        return state.withLock { s in
            guard s.capBytesPerSec > 0 else { return 0 }
            return tr_pacer_reserve(&s.clock, &s.capBytesPerSec, nowNs(), UInt64(bytes))
        }
    }

    func reserveDelayNs(bytes: Int) -> UInt64 {
        let target = reserveDeadlineNs(bytes: bytes)
        guard target > 0 else { return 0 }
        let now = nowNs()
        return target > now ? (target - now) : 0
    }

    func pace(bytes: Int) async throws {
        let target = reserveDeadlineNs(bytes: bytes)
        while target > 0 {
            let now = nowNs()
            if now >= target || currentCapBytesPerSec == 0 { return }
            let waitNs = min(Self.maxSingleWaitNs, target - now)
            if waitNs < TR_PACER_MIN_WAIT_NS { return }
            try await Task.sleep(nanoseconds: waitNs)
        }
    }
}

struct HTTPRequest: Sendable {
    let method: String
    let path: String
    let query: [String: String]
    let headers: [String: String]
    let clientIP: String
    let clientPort: UInt16
    let isTLS: Bool
    let contentLength: Int?
    fileprivate let connection: TailHTTPConnection

    func nextBodyChunk() async throws -> Data? {
        try await connection.nextBodyChunk()
    }

    func readBodyData(maxBytes: Int) async throws -> Data {
        if let count = contentLength, count > maxBytes { throw HTTPBodyError.payloadTooLarge }
        var data = Data()
        while let chunk = try await nextBodyChunk() {
            guard chunk.count <= maxBytes - data.count else { throw HTTPBodyError.payloadTooLarge }
            data.append(chunk)
        }
        return data
    }
}

enum HTTPBodyError: Error {
    case payloadTooLarge
}

enum HTTPFileIO {
    private static let queue = DispatchQueue(label: "com.reddawn.tailremote.http.fileio", qos: .utility, attributes: .concurrent)

    @inline(never)
    private static func runErased(_ operation: @escaping @Sendable () throws -> any Sendable) async throws -> any Sendable {
        try await withCheckedThrowingContinuation { (continuation: CheckedContinuation<any Sendable, Error>) in
            queue.async {
                do {
                    continuation.resume(returning: try operation())
                } catch {
                    continuation.resume(throwing: error)
                }
            }
        }
    }

    static func run<T: Sendable>(_ operation: @escaping @Sendable () throws -> T) async throws -> T {
        try await runErased { try operation() } as! T
    }

    static func async(_ operation: @escaping @Sendable () -> Void) {
        queue.async(execute: operation)
    }
}

struct HTTPFileBody: Sendable {
    let handle: FileHandle
    let count: Int
    init(url: URL) throws {
        let fd = Darwin.open(url.path, O_RDONLY | O_NONBLOCK | O_CLOEXEC)
        guard fd >= 0 else { throw CocoaError(.fileReadUnknown) }
        var st = stat()
        guard fstat(fd, &st) == 0, (st.st_mode & S_IFMT) == S_IFREG, st.st_size >= 0 else {
            Darwin.close(fd)
            throw CocoaError(.fileReadUnknown)
        }
        self.handle = FileHandle(fileDescriptor: fd, closeOnDealloc: true)
        self.count = Int(st.st_size)
    }
}

private final class HTTPStream: NWProtocolFramerImplementation {
    static let label = "TailRemote.HTTPStream"
    static let definition = NWProtocolFramer.Definition(implementation: HTTPStream.self)

    private let message: NWProtocolFramer.Message

    required init(framer: NWProtocolFramer.Instance) { message = NWProtocolFramer.Message(instance: framer) }
    func start(framer: NWProtocolFramer.Instance) -> NWProtocolFramer.StartResult {
        framer.passThroughOutput()
        return .ready
    }
    func handleInput(framer: NWProtocolFramer.Instance) -> Int {
        while true {
            var count = 0
            var complete = false
            _ = framer.parseInput(minimumIncompleteLength: 1, maximumLength: 65536) { buffer, end in
                count = buffer?.count ?? 0
                complete = end
                return 0
            }
            guard count > 0 else {
                if complete { _ = framer.deliverInputNoCopy(length: 0, message: message, isComplete: true) }
                return 1
            }
            guard framer.deliverInputNoCopy(length: count, message: message, isComplete: false) else { return 0 }
        }
    }
    func handleOutput(framer: NWProtocolFramer.Instance, message: NWProtocolFramer.Message, messageLength: Int, isComplete: Bool) {}
    func wakeup(framer: NWProtocolFramer.Instance) {}
    func stop(framer: NWProtocolFramer.Instance) -> Bool { true }
    func cleanup(framer: NWProtocolFramer.Instance) {}
}

actor TailHTTPServer {
    typealias Handler = @Sendable (HTTPRequest) async -> HostResponse
    private let host: String
    private let port: UInt16
    private let reuse: Bool
    private let identity: DirectIdentity?
    private let timeout: TimeInterval
    private let pacer: HTTPTransferPacer
    private var listener: NWListener?
    private var startup: Result<Void, Error>?
    private var waiters: [CheckedContinuation<Void, Error>] = []
    private var stopWaiters: [CheckedContinuation<Void, Never>] = []
    private var stopping = false
    private var running: CheckedContinuation<Void, Error>?
    private var connections: [UUID: NWConnection] = [:]
    private var transfers: [UUID: Task<Void, Never>] = [:]
    private(set) var listeningPort: UInt16?

    init(host: String, port: UInt16, reuse: Bool = false, timeout: TimeInterval = 300, pacer: HTTPTransferPacer = .shared, identity: DirectIdentity? = nil) {
        self.identity = identity
        self.host = host; self.port = port; self.reuse = reuse; self.timeout = timeout; self.pacer = pacer
    }
    func waitUntilListening() async throws {
        if let startup { return try startup.get() }
        try await withCheckedThrowingContinuation { waiters.append($0) }
    }
    func run(onListening: @escaping @Sendable () async throws -> Void = {}, handler: @escaping Handler) async throws {
        do {
            let parameters = NWParameters.tcp
            parameters.defaultProtocolStack.applicationProtocols.insert(NWProtocolFramer.Options(definition: HTTPStream.definition), at: 0)
            parameters.requiredLocalEndpoint = .hostPort(host: NWEndpoint.Host(host), port: NWEndpoint.Port(rawValue: port)!)
            parameters.allowLocalEndpointReuse = reuse
            let listener = try NWListener(using: parameters)
            self.listener = listener
            listener.stateUpdateHandler = { state in
                Task { await self.changed(state, onListening: onListening) }
            }
            listener.newConnectionHandler = { connection in
                Task { await self.accept(connection, handler: handler) }
            }
            try await withCheckedThrowingContinuation { continuation in
                running = continuation
                listener.start(queue: .global(qos: .userInitiated))
            }
        } catch {
            finishStartup(.failure(error))
            throw error
        }
    }
    private func finishStartup(_ result: Result<Void, Error>) {
        guard startup == nil else { return }
        startup = result
        for waiter in waiters { waiter.resume(with: result) }
        waiters.removeAll()
    }
    private func changed(_ state: NWListener.State, onListening: @Sendable () async throws -> Void) async {
        switch state {
        case .ready:
            listeningPort = listener?.port?.rawValue
            do {
                try await onListening()
                guard !stopping else { return }
                finishStartup(.success(()))
            } catch {
                finishStartup(.failure(error))
                listener?.cancel()
                running?.resume(throwing: error); running = nil
            }
        case .waiting(let error):
            if startup == nil {
                finishStartup(.failure(error))
                listener?.cancel()
                running?.resume(throwing: error); running = nil
            }
        case .failed(let error):
            finishStartup(.failure(error))
            listeningPort = nil
            listener?.cancel()
            running?.resume(throwing: error); running = nil
        case .cancelled:
            listener = nil
            listeningPort = nil
            for waiter in stopWaiters { waiter.resume() }
            stopWaiters.removeAll()
        default: break
        }
    }
    private func accept(_ connection: NWConnection, handler: @escaping Handler) {
        guard !stopping else { connection.cancel(); return }
        let id = UUID()
        connections[id] = connection
        let queue = DispatchQueue(label: "TailRemote.TailHTTPConnection", qos: .userInitiated)
        let transfer = Task {
            await TailHTTPConnection(connection, queue: queue, timeout: timeout, pacer: pacer, identity: identity).serve(handler)
            self.finished(id)
        }
        transfers[id] = transfer
        connection.stateUpdateHandler = { [weak connection] state in
            switch state {
            case .failed:
                connection?.cancel()
                transfer.cancel()
            case .cancelled:
                transfer.cancel()
            default: break
            }
        }
        connection.start(queue: queue)
    }
    private func finished(_ id: UUID) {
        connections[id]?.stateUpdateHandler = nil
        connections[id] = nil
        transfers[id] = nil
    }
    func stop() async {
        stopping = true
        if let listener {
            await withCheckedContinuation { continuation in
                stopWaiters.append(continuation)
                listener.cancel()
            }
        }
        for connection in connections.values { connection.cancel() }
        let active = Array(transfers.values)
        for transfer in active { transfer.cancel() }
        for transfer in active { await transfer.value }
        connections.removeAll()
        finishStartup(.failure(CancellationError()))
        running?.resume(); running = nil
    }
}

/// Each connection has one task and one pull consumer; buffered bytes survive request boundaries.
final class TailHTTPConnection: @unchecked Sendable {
    private static let crlf = "\r\n".data(using: .utf8)!
    private static let headerEnd = "\r\n\r\n".data(using: .utf8)!
    private static let continueResponse = "HTTP/1.1 100 Continue\r\n\r\n".data(using: .utf8)!

    private let connection: NWConnection
    private let identity: DirectIdentity?
    private let timeout: TimeInterval
    private let pacer: HTTPTransferPacer
    private let timer: DispatchSourceTimer
    private var buffer = Data()
    private var eof = false
    private var first = true
    private var tls: DirectTLS?
    private var remaining = 0
    private var chunked = false
    private var chunkRemaining = 0
    private var bodyComplete = true
    private var bodyFailed = false
    private var expectContinue = false
    struct FramingError: Error { let status: Int }

    init(_ connection: NWConnection, queue: DispatchQueue, timeout: TimeInterval, pacer: HTTPTransferPacer = .shared, identity: DirectIdentity? = nil) {
        self.identity = identity
        self.connection = connection
        self.timeout = timeout
        self.pacer = pacer
        timer = DispatchSource.makeTimerSource(queue: queue)
        timer.setEventHandler { connection.cancel() }
        timer.activate()
    }
    private func receive() async throws {
        guard !eof else { throw FramingError(status: 400) }
        if timeout > 0 { timer.schedule(deadline: .now() + timeout) }
        let (data, complete): (Data?, Bool) = try await withCheckedThrowingContinuation { continuation in
            connection.receive(minimumIncompleteLength: 1, maximumLength: 65536) { data, _, complete, error in
                self.timer.schedule(deadline: .distantFuture)
                if let error { continuation.resume(throwing: error) }
                else { continuation.resume(returning: (data, complete)) }
            }
        }
        eof = complete
        if var data, !data.isEmpty {
            if first {
                first = false
                if let identity, data.first == 0x16 { tls = try DirectTLS(identity) }
            }
            if let tls {
                let (plain, output, closed) = try tls.feed(data)
                if !output.isEmpty { try await sendRaw(output) }
                eof = complete || closed
                data = plain
            }
            if buffer.isEmpty { buffer = data } else { buffer.append(data) }
        }
        if buffer.isEmpty && eof { throw FramingError(status: 400) }
    }
    private func consume(_ count: Int) -> Data {
        if count == buffer.count {
            let result = buffer
            buffer = Data()
            return result
        }
        let result = buffer.prefix(count)
        discard(count)
        return result
    }
    private func discard(_ count: Int) {
        buffer.removeFirst(count)
        if buffer.isEmpty {
            buffer = Data()
        } else if buffer.startIndex >= 65536 {
            buffer = Data(buffer)
        }
    }
    private func block(until delimiter: Data, limit: Int, status: Int = 400) async throws -> Data {
        while true {
            if let range = buffer.range(of: delimiter) {
                guard buffer.distance(from: buffer.startIndex, to: range.upperBound) <= limit else { throw FramingError(status: status) }
                let result = Data(buffer[..<range.lowerBound])
                discard(range.upperBound - buffer.startIndex)
                return result
            }
            guard buffer.count < limit else { throw FramingError(status: status) }
            try await receive()
        }
    }
    private static func asciiLowercased(_ bytes: UnsafeBufferPointer<UInt8>, _ start: Int, _ end: Int) -> String {
        String(unsafeUninitializedCapacity: end - start) { out in
            for i in 0..<(end - start) {
                out[i] = tailhttp_ascii_lower(bytes[start + i])
            }
            return end - start
        }
    }
    private static func strictUTF8(_ bytes: UnsafeBufferPointer<UInt8>, _ start: Int, _ end: Int) throws -> String {
        guard let s = String(bytes: UnsafeBufferPointer(rebasing: bytes[start..<end]), encoding: .utf8) else {
            throw FramingError(status: 400)
        }
        return s
    }
    private static func decodeSlice(_ base: UnsafePointer<CChar>, _ len: Int, plusSpace: Bool) throws -> String {
        var buf = [CChar](repeating: 0, count: len + 1)
        var outLen = 0
        let ok = buf.withUnsafeMutableBufferPointer { dst in
            tailhttp_percent_decode_slice(base, len, dst.baseAddress, dst.count, &outLen, true, plusSpace, true)
        }
        guard ok else { throw FramingError(status: 400) }
        return try buf.withUnsafeBytes { raw in
            let u8 = raw.bindMemory(to: UInt8.self)
            guard let s = String(bytes: UnsafeBufferPointer(rebasing: u8[0..<outLen]), encoding: .utf8) else {
                throw FramingError(status: 400)
            }
            return s
        }
    }
    private static func validateLineBytes(_ data: Data) throws {
        try data.withUnsafeBytes { raw in
            let u8 = raw.bindMemory(to: UInt8.self)
            if u8.isEmpty { return }
            var sawCr: UInt8 = 0
            var used = 0
            var payLen = 0
            let st = tailhttp_scan_line_chunk(u8.baseAddress, u8.count, &sawCr, &used, &payLen, nil)
            guard st == TAILHTTP_LINE_INCOMPLETE && sawCr == 0 && used == u8.count else {
                throw FramingError(status: 400)
            }
        }
    }
    private func parseRequest(_ data: Data) throws -> HTTPRequest {
        var method = ""
        var decodedPath = ""
        var query: [String: String] = [:]
        var headers: [String: String] = [:]
        var framing = tailhttp_framing_t()
        try data.withUnsafeBytes { raw in
            let bytes = raw.bindMemory(to: UInt8.self)
            let count = bytes.count
            guard count > 0, let u8Base = bytes.baseAddress else {
                throw FramingError(status: 400)
            }
            var pos = 0
            var isFirst = true
            while pos <= count {
                var sawCr: UInt8 = 0
                var used = 0
                var lineLen = 0
                let st = tailhttp_scan_line_chunk(u8Base + pos, count - pos, &sawCr, &used, &lineLen, nil)
                let nextPos: Int
                if st == TAILHTTP_LINE_OK {
                    guard pos + used < count else { throw FramingError(status: 400) }
                    nextPos = pos + used
                } else if st == TAILHTTP_LINE_INCOMPLETE && sawCr == 0 && used == count - pos {
                    nextPos = count + 1
                } else {
                    throw FramingError(status: 400)
                }

                if isFirst {
                    isFirst = false
                    var rl = tailhttp_req_line_t()
                    try bytes.withMemoryRebound(to: CChar.self) { chars in
                        guard let cBase = chars.baseAddress else { throw FramingError(status: 400) }
                        let linePtr = cBase + pos
                        guard tailhttp_parse_request_line(linePtr, lineLen, false, &rl) else {
                            throw FramingError(status: 400)
                        }
                        decodedPath = try Self.decodeSlice(linePtr + rl.path_off, rl.path_len, plusSpace: false)
                        if rl.has_query != 0 {
                            var qcur = rl.query_off
                            let qEnd = rl.query_off + rl.query_len
                            while qcur <= qEnd {
                                var amp = qcur
                                while amp < qEnd && chars[pos + amp] != 38 { amp += 1 }
                                if amp > qcur {
                                    var eq = qcur
                                    while eq < amp && chars[pos + eq] != 61 { eq += 1 }
                                    let k = try Self.decodeSlice(linePtr + qcur, eq - qcur, plusSpace: true)
                                    let v = eq < amp ? try Self.decodeSlice(linePtr + eq + 1, amp - (eq + 1), plusSpace: true) : ""
                                    query[k] = v
                                }
                                if amp == qEnd { break }
                                qcur = amp + 1
                            }
                        }
                    }
                    method = try Self.strictUTF8(bytes, pos + rl.method_off, pos + rl.method_off + rl.method_len)
                } else {
                    var hl = tailhttp_hdr_line_t()
                    try bytes.withMemoryRebound(to: CChar.self) { chars in
                        guard let cBase = chars.baseAddress else { throw FramingError(status: 400) }
                        let linePtr = cBase + pos
                        guard tailhttp_parse_header_line(linePtr, lineLen, &hl),
                              tailhttp_framing_on_header(&framing, linePtr + hl.name_off, hl.name_len,
                                                         linePtr + hl.val_off, hl.val_len) else {
                            throw FramingError(status: 400)
                        }
                    }
                    let name = Self.asciiLowercased(bytes, pos + hl.name_off, pos + hl.name_off + hl.name_len)
                    let value = try Self.strictUTF8(bytes, pos + hl.val_off, pos + hl.val_off + hl.val_len)
                    if name == "content-length" {
                        headers[name] = String(framing.content_length)
                    } else if let previous = headers[name] {
                        headers[name] = previous + (name == "cookie" ? "; " : ", ") + value
                    } else {
                        headers[name] = value
                    }
                }
                pos = nextPos
            }
        }
        remaining = framing.has_content_length != 0 ? Int(framing.content_length) : 0
        chunked = framing.chunked != 0
        chunkRemaining = 0
        bodyComplete = !chunked && remaining == 0
        bodyFailed = false
        expectContinue = headers["expect"]?.lowercased() == "100-continue" && method == "POST"
        let ip: String
        let clientPort: UInt16
        if case .hostPort(let host, let port) = connection.endpoint {
            ip = "\(host)"
            clientPort = port.rawValue
        } else {
            ip = "unknown"
            clientPort = 0
        }
        return HTTPRequest(
            method: method,
            path: decodedPath,
            query: query,
            headers: headers,
            clientIP: ip,
            clientPort: clientPort,
            isTLS: tls != nil,
            contentLength: chunked ? nil : remaining,
            connection: self
        )
    }
    private static func parseChunkSize(_ line: Data) throws -> Int {
        try validateLineBytes(line)
        return try line.withUnsafeBytes { raw in
            let chars = raw.bindMemory(to: CChar.self)
            guard let base = chars.baseAddress else { throw FramingError(status: 400) }
            var size: UInt64 = 0
            guard tailhttp_parse_chunk_line(base, chars.count, &size) else {
                throw FramingError(status: 400)
            }
            return Int(size)
        }
    }
    fileprivate func nextBodyChunk() async throws -> Data? {
        do {
            if expectContinue {
                expectContinue = false
                try await send(Self.continueResponse)
            }
            if bodyComplete { return nil }
            if chunked && chunkRemaining == 0 {
                let line = try await block(until: Self.crlf, limit: 256)
                let count = try Self.parseChunkSize(line)
                chunkRemaining = count
                if count == 0 {
                    var trailerBytes = 0
                    while true {
                        let trailer = try await block(until: Self.crlf, limit: 8192)
                        try Self.validateLineBytes(trailer)
                        trailerBytes += trailer.count + 2
                        guard trailerBytes <= 8192 else { throw FramingError(status: 400) }
                        if trailer.isEmpty { break }
                        try trailer.withUnsafeBytes { raw in
                            let chars = raw.bindMemory(to: CChar.self)
                            var hl = tailhttp_hdr_line_t()
                            guard let base = chars.baseAddress,
                                  tailhttp_parse_header_line(base, chars.count, &hl) else {
                                throw FramingError(status: 400)
                            }
                        }
                    }
                    bodyComplete = true; return nil
                }
            }
            while buffer.isEmpty { try await receive() }
            let size = min(chunked ? chunkRemaining : remaining, buffer.count)
            let data = consume(size)
            if chunked {
                chunkRemaining -= size
                if chunkRemaining == 0 {
                    while buffer.count < 2 { try await receive() }
                    guard consume(2) == Self.crlf else { throw FramingError(status: 400) }
                }
            } else {
                remaining -= size; bodyComplete = remaining == 0
            }
            return data
        } catch { bodyFailed = true; throw error }
    }
    private func send(_ data: Data) async throws {
        try await sendRaw(tls?.encode(data) ?? data)
    }
    private func sendRaw(_ data: Data) async throws {
        if timeout > 0 { timer.schedule(deadline: .now() + timeout) }
        try await withCheckedThrowingContinuation { (continuation: CheckedContinuation<Void, Error>) in
            connection.send(content: data, completion: .contentProcessed { error in
                self.timer.schedule(deadline: .distantFuture)
                if let error { continuation.resume(throwing: error) } else { continuation.resume() }
            })
        }
    }
    private func lingerClose() async {
        // RFC 9112 §9.6: send TCP FIN and briefly drain unread request bytes.
        timer.schedule(deadline: .now() + 2.0)
        defer { timer.schedule(deadline: .distantFuture) }
        let finSent: Bool = await withCheckedContinuation { continuation in
            connection.send(content: nil, contentContext: .finalMessage, isComplete: true, completion: .contentProcessed { error in
                continuation.resume(returning: error == nil)
            })
        }
        guard finSent, !eof else { return }
        var drained = 0
        let maxDrain = 2 * 1024 * 1024
        while drained < maxDrain {
            let (count, complete): (Int, Bool) = await withCheckedContinuation { continuation in
                connection.receive(minimumIncompleteLength: 1, maximumLength: 65536) { data, _, complete, error in
                    if error != nil { continuation.resume(returning: (0, true)) }
                    else { continuation.resume(returning: (data?.count ?? 0, complete)) }
                }
            }
            drained += count
            if complete || count == 0 { break }
        }
    }
    private static func appendSanitized(_ s: String, to out: inout [UInt8]) {
        for b in s.utf8 where b != 13 && b != 10 { out.append(b) }
    }
    private static func formatHeader(_ response: HostResponse, close: Bool) -> Data {
        let phrase = HTTPURLResponse.localizedString(forStatusCode: response.status)
        let length = response.file?.count ?? response.body.count
        var out = Array("HTTP/1.1 \(response.status) \(phrase)\r\ncontent-length: \(length)\r\n".utf8)
        if close { out.append(contentsOf: "connection: close\r\n".utf8) }
        for (key, value) in response.headers {
            let lower = key.lowercased()
            if lower == "content-length" || (close && lower == "connection") { continue }
            appendSanitized(key, to: &out)
            out.append(58); out.append(32)
            appendSanitized(value, to: &out)
            out.append(13); out.append(10)
        }
        out.append(13); out.append(10)
        return Data(out)
    }
    private static func wantsClose(_ request: HTTPRequest) -> Bool {
        guard let conn = request.headers["connection"] else { return false }
        for part in conn.lowercased().split(separator: ",") {
            if part.trimmingCharacters(in: .whitespaces) == "close" { return true }
        }
        return false
    }
    private func send(_ response: HostResponse, head: Bool, close: Bool) async throws {
        try await send(Self.formatHeader(response, close: close))
        guard !head else { return }
        if let file = response.file {
            var remaining = file.count
            while remaining > 0 {
                let count = min(65536, remaining)
                let chunk = try await HTTPFileIO.run { try file.handle.read(upToCount: count) }
                guard let data = chunk, !data.isEmpty else { throw FramingError(status: 500) }
                try await pacer.pace(bytes: data.count)
                try await send(data); remaining -= data.count
            }
        } else if !response.body.isEmpty { try await send(response.body) }
    }
    func serve(_ handler: TailHTTPServer.Handler) async {
        defer { timer.cancel(); connection.cancel() }
        while true {
            let request: HTTPRequest
            do {
                let rawHeader = try await block(until: Self.headerEnd, limit: 32768, status: 431)
                request = try parseRequest(rawHeader)
            } catch let error as FramingError {
                if !buffer.isEmpty || !eof {
                    try? await send(.error("Invalid HTTP request.", status: error.status), head: false, close: true)
                }
                return
            } catch { return }
            let response = await handler(request)
            let close = !bodyComplete || bodyFailed || Self.wantsClose(request)
            let sent: Bool
            do {
                try await send(response, head: request.method == "HEAD", close: close)
                sent = true
            } catch {
                sent = false
            }
            if let file = response.file {
                try? await HTTPFileIO.run { try file.handle.close() }
            }
            if close || !sent {
                if sent, let tls { try? await sendRaw(tls.encode(nil)) }
                if sent && !bodyComplete {
                    await lingerClose()
                }
                return
            }
        }
    }
}
