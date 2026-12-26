import CTailRTC
import Foundation

private final class EmbeddedHostBox: @unchecked Sendable {
    var server: HostHTTPServer?
    var controller: HostController?
    var runTask: Task<Void, Never>?
    var port: UInt16 = 0
}

private func writeError(_ message: String, _ buf: UnsafeMutablePointer<CChar>?, _ cap: Int) {
    guard let buf, cap > 0 else { return }
    let bytes = Array(message.utf8.prefix(cap - 1))
    for i in 0..<bytes.count {
        buf[i] = CChar(bitPattern: bytes[i])
    }
    buf[bytes.count] = 0
}

@_cdecl("tr_embedded_start")
public func tr_embedded_start(
    _ port: UInt16,
    _ webDir: UnsafePointer<CChar>?,
    _ errBuf: UnsafeMutablePointer<CChar>?,
    _ errCap: Int
) -> UnsafeMutableRawPointer? {
    guard let webDir else {
        writeError("web_dir is required", errBuf, errCap)
        return nil
    }
    let webURL = URL(fileURLWithPath: String(cString: webDir), isDirectory: true)
    let box = EmbeddedHostBox()
    let semaphore = DispatchSemaphore(value: 0)
    var startError: String?

    Task.detached(priority: .userInitiated) {
        do {
            let controller = await HostActor.run { HostController() }
            let server = HostHTTPServer(
                webRoot: webURL,
                port: port,
                handler: { req in
                    await HostActor.run {
                        Task { await controller.handle(req) }
                    }.value
                },
                createUpload: { filename, destination, relativePath, transferId, isDirectory, destinationPath in
                    try await HostActor.run {
                        try controller.transfer.createUploadFileWithLease(
                            filename: filename,
                            destination: destination,
                            relativePath: relativePath,
                            transferId: transferId,
                            isDirectory: isDirectory,
                            destinationPath: destinationPath
                        )
                    }
                },
                downloadLookup: { token in
                    await HostActor.run {
                        guard let entry = controller.transfer.download(for: token) else { return nil }
                        return (entry.url, entry.name)
                    }
                },
                appleTouchIconProvider: { nil }
            )
            box.controller = controller
            box.server = server
            let runTask = Task {
                do {
                    try await server.run()
                } catch is CancellationError {
                } catch {
                    NSLog("TailRemote embedded HTTP error: %@", error.localizedDescription)
                }
            }
            box.runTask = runTask
            try await server.waitUntilListening()
            guard let boundPort = await server.listeningPort, boundPort > 0 else {
                await server.stop()
                runTask.cancel()
                throw PlatformError("TailRemote failed to bind loopback HTTP port", status: 500)
            }
            box.port = boundPort
        } catch {
            startError = error.localizedDescription
        }
        semaphore.signal()
    }

    if semaphore.wait(timeout: .now() + .seconds(10)) == .timedOut {
        writeError("TailRemote embedded host timed out while starting", errBuf, errCap)
        return nil
    }
    if let startError {
        writeError(startError, errBuf, errCap)
        return nil
    }
    return Unmanaged.passRetained(box).toOpaque()
}

@_cdecl("tr_embedded_http_port")
public func tr_embedded_http_port(_ handle: UnsafeRawPointer?) -> UInt16 {
    guard let handle else { return 0 }
    let box = Unmanaged<EmbeddedHostBox>.fromOpaque(handle).takeUnretainedValue()
    return box.port
}

@_cdecl("tr_embedded_has_udp_port")
public func tr_embedded_has_udp_port(_ handle: UnsafeRawPointer?, _ udpPort: UInt16) -> Int32 {
    guard handle != nil else { return 0 }
    return tailrtc_is_active_local_port(udpPort)
}

@_cdecl("tr_embedded_stop")
public func tr_embedded_stop(_ handle: UnsafeMutableRawPointer?) {
    guard let handle else { return }
    let box = Unmanaged<EmbeddedHostBox>.fromOpaque(handle).takeRetainedValue()
    let semaphore = DispatchSemaphore(value: 0)
    Task.detached(priority: .userInitiated) {
        if let server = box.server {
            await server.stop()
        }
        box.runTask?.cancel()
        if let controller = box.controller {
            await HostActor.run {
                controller.media.endDirectViewers()
            }
        }
        semaphore.signal()
    }
    _ = semaphore.wait(timeout: .now() + .seconds(5))
}
