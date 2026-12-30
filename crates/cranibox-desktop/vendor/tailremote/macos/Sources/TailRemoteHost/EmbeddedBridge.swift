import AppKit
import CTailRTC
import Foundation
import UniformTypeIdentifiers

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
            if PrivacyScreen.shared.currentEnabled() {
                try? await controller.setPrivacyScreen(false)
            }
        }
        semaphore.signal()
    }
    _ = semaphore.wait(timeout: .now() + .seconds(5))
}

// MARK: - Native viewer clipboard C ABI (used by CraniBox desktop gateway on macOS)

private func allocCopy(_ data: Data, _ outPtr: UnsafeMutablePointer<UnsafeMutablePointer<UInt8>?>?, _ outLen: UnsafeMutablePointer<Int>?) -> Bool {
    guard !data.isEmpty else {
        outPtr?.pointee = nil
        outLen?.pointee = 0
        return true
    }
    guard let raw = malloc(data.count) else { return false }
    let typed = raw.assumingMemoryBound(to: UInt8.self)
    data.copyBytes(to: typed, count: data.count)
    outPtr?.pointee = typed
    outLen?.pointee = data.count
    return true
}

@_cdecl("cb_clipboard_free")
public func cb_clipboard_free(_ ptr: UnsafeMutablePointer<UInt8>?) {
    if let ptr { free(ptr) }
}

@_cdecl("cb_clipboard_read")
public func cb_clipboard_read(
    _ outKind: UnsafeMutablePointer<Int32>?,
    _ outSeq: UnsafeMutablePointer<UInt64>?,
    _ outData: UnsafeMutablePointer<UnsafeMutablePointer<UInt8>?>?,
    _ outLen: UnsafeMutablePointer<Int>?,
    _ outExtra: UnsafeMutablePointer<UnsafeMutablePointer<UInt8>?>?,
    _ outExtraLen: UnsafeMutablePointer<Int>?
) -> Int32 {
    outKind?.pointee = 0
    outSeq?.pointee = 0
    outData?.pointee = nil
    outLen?.pointee = 0
    outExtra?.pointee = nil
    outExtraLen?.pointee = 0

    let pb = NSPasteboard.general
    outSeq?.pointee = UInt64(bitPattern: Int64(pb.changeCount))
    let types = pb.types ?? []
    let concealed = NSPasteboard.PasteboardType("org.nspasteboard.ConcealedType")
    let transient = NSPasteboard.PasteboardType("org.nspasteboard.TransientType")
    if types.contains(concealed) || types.contains(transient) {
        return 0
    }

    // 1. Copied Finder files/folders.
    if let urls = pb.readObjects(forClasses: [NSURL.self], options: [.urlReadingFileURLsOnly: true]) as? [URL],
       !urls.isEmpty {
        var joined = Data()
        for url in urls.prefix(64) {
            let path = url.path
            if !path.isEmpty {
                joined.append(contentsOf: path.utf8)
                joined.append(0)
            }
        }
        if !joined.isEmpty {
            guard allocCopy(joined, outData, outLen) else { return -1 }
            outKind?.pointee = 3
            return 0
        }
    }

    // 2. Copied image (screenshot, Preview, browser copy-image, etc.).
    let hasImage = types.contains { type in
        type == .png || type == .tiff || UTType(type.rawValue)?.conforms(to: .image) == true
    }
    if hasImage, let png = PlatformTransfer.extractPasteboardPng(pb), !png.isEmpty, png.count <= 32 * 1024 * 1024 {
        guard allocCopy(png, outData, outLen) else { return -1 }
        outKind?.pointee = 2
        return 0
    }

    // 3. Text / HTML.
    let text = pb.string(forType: .string) ?? ""
    let html = pb.string(forType: .html) ?? ""
    let maxBytes = 2 * 1024 * 1024
    if !text.isEmpty || !html.isEmpty {
        let textData = Data(text.utf8)
        let htmlData = Data(html.utf8)
        if textData.count <= maxBytes && htmlData.count <= maxBytes {
            guard allocCopy(textData, outData, outLen) else { return -1 }
            if !htmlData.isEmpty && PlatformTransfer.htmlContainsMedia(html) {
                if !allocCopy(htmlData, outExtra, outExtraLen) {
                    cb_clipboard_free(outData?.pointee)
                    outData?.pointee = nil
                    outLen?.pointee = 0
                    return -1
                }
            }
            outKind?.pointee = 1
            return 0
        }
    }
    return 0
}

@_cdecl("cb_clipboard_write_text")
public func cb_clipboard_write_text(
    _ textPtr: UnsafePointer<UInt8>?,
    _ textLen: Int,
    _ htmlPtr: UnsafePointer<UInt8>?,
    _ htmlLen: Int,
    _ outSeq: UnsafeMutablePointer<UInt64>?
) -> Int32 {
    let pb = NSPasteboard.general
    pb.clearContents()
    if let htmlPtr, htmlLen > 0,
       let html = String(bytes: UnsafeBufferPointer(start: htmlPtr, count: htmlLen), encoding: .utf8),
       !html.isEmpty {
        pb.setString(html, forType: .html)
    }
    if let textPtr, textLen > 0,
       let text = String(bytes: UnsafeBufferPointer(start: textPtr, count: textLen), encoding: .utf8) {
        pb.setString(text, forType: .string)
    }
    outSeq?.pointee = UInt64(bitPattern: Int64(pb.changeCount))
    return 0
}

@_cdecl("cb_clipboard_write_image")
public func cb_clipboard_write_image(
    _ pngPtr: UnsafePointer<UInt8>?,
    _ pngLen: Int,
    _ outSeq: UnsafeMutablePointer<UInt64>?
) -> Int32 {
    guard let pngPtr, pngLen > 0, pngLen <= 32 * 1024 * 1024 else { return -1 }
    let data = Data(bytes: pngPtr, count: pngLen)
    let pb = NSPasteboard.general
    pb.clearContents()
    pb.setData(data, forType: .png)
    if let image = NSImage(data: data), let tiff = image.tiffRepresentation {
        pb.setData(tiff, forType: .tiff)
    }
    outSeq?.pointee = UInt64(bitPattern: Int64(pb.changeCount))
    return 0
}

@_cdecl("cb_clipboard_write_files")
public func cb_clipboard_write_files(
    _ pathsPtr: UnsafePointer<UInt8>?,
    _ pathsLen: Int,
    _ outSeq: UnsafeMutablePointer<UInt64>?
) -> Int32 {
    guard let pathsPtr, pathsLen > 0 else { return -1 }
    let data = Data(bytes: pathsPtr, count: pathsLen)
    let urls: [NSURL] = data.split(separator: 0).compactMap { slice in
        guard let path = String(bytes: slice, encoding: .utf8), !path.isEmpty else { return nil }
        return URL(fileURLWithPath: path) as NSURL
    }
    guard !urls.isEmpty else { return -1 }
    let pb = NSPasteboard.general
    pb.clearContents()
    if urls.count == 1,
       let path = urls[0].path,
       ["png", "jpg", "jpeg", "webp", "gif"].contains(URL(fileURLWithPath: path).pathExtension.lowercased()),
       let image = NSImage(contentsOfFile: path) {
        pb.writeObjects([image, urls[0]])
    } else {
        pb.writeObjects(urls)
    }
    outSeq?.pointee = UInt64(bitPattern: Int64(pb.changeCount))
    return 0
}
