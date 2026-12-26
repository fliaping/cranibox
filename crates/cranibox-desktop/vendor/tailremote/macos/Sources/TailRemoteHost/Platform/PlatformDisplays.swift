import AppKit
import ColorSync
import VirtualDisplay

@HostActor
final class PlatformDisplays {
    private struct VirtualSpec {
        let width: Int
        let height: Int
        let hiDPI: Bool

        var dictionary: [String: Any] { ["width": width, "height": height, "hiDPI": hiDPI] }

        init(width: Int, height: Int, hiDPI: Bool) {
            self.width = width; self.height = height; self.hiDPI = hiDPI
        }

        init?(dictionary dict: [String: Any]) {
            guard let w = JSONObject.int(dict, "width"),
                  let h = JSONObject.int(dict, "height"),
                  let d = JSONObject.bool(dict, "hiDPI") else { return nil }
            width = w; height = h; hiDPI = d
        }
    }

    private struct Settings {
        var virtualDisplay: VirtualSpec?
        var originalModes: [String: PlatformDisplayMode]?
        var appliedModes: [String: PlatformDisplayMode]?

        init() {}

        init(dictionary dict: [String: Any]) {
            if let v = dict["virtualDisplay"] as? [String: Any] {
                virtualDisplay = VirtualSpec(dictionary: v)
            }
            if let orig = dict["originalModes"] as? [String: Any] {
                var map: [String: PlatformDisplayMode] = [:]
                for (k, v) in orig {
                    if let obj = v as? [String: Any], let m = PlatformDisplayMode(dictionary: obj) { map[k] = m }
                }
                originalModes = map
            }
            if let applied = dict["appliedModes"] as? [String: Any] {
                var map: [String: PlatformDisplayMode] = [:]
                for (k, v) in applied {
                    if let obj = v as? [String: Any], let m = PlatformDisplayMode(dictionary: obj) { map[k] = m }
                }
                appliedModes = map
            }
        }
    }

    private let file: URL
    private var monitor: TVVirtualMonitor?
    private var configuringVirtual = false
    private var settings = Settings()

    init(settingsURL: URL? = nil) {
        let support = FileManager.default.urls(for: .applicationSupportDirectory, in: .userDomainMask)[0]
        file = settingsURL ?? support.appending(path: "TailRemote/settings.json")
    }

    @inline(never)
    private func loadSavedVirtualSpec() throws -> VirtualSpec? {
        guard FileManager.default.fileExists(atPath: file.path) else { return nil }
        let dict = try JSONObject.decode(Data(contentsOf: file))
        settings = Settings(dictionary: dict)
        return settings.virtualDisplay
    }

    func restoreVirtual() async throws {
        if let spec = try loadSavedVirtualSpec() {
            try await apply(spec)
        }
    }

    func setVirtual(width: Int, height: Int, hiDPI: Bool) async throws {
        let spec = VirtualSpec(width: width, height: height, hiDPI: hiDPI)
        try await apply(spec)
        var next = settings
        next.virtualDisplay = spec
        next.originalModes?["virtual"] = nil
        next.appliedModes?["virtual"] = nil
        try save(next)
    }

    func removeVirtual() throws {
        guard !configuringVirtual else { throw PlatformError("A virtual display change is in progress.", status: 409) }
        var next = settings
        next.virtualDisplay = nil
        next.originalModes?["virtual"] = nil
        next.appliedModes?["virtual"] = nil
        try save(next)
        monitor = nil
    }

    @inline(never)
    private func prepareVirtualApply(_ spec: VirtualSpec) throws -> (
        display: TVVirtualMonitor,
        bounds: [CGDirectDisplayID: CGRect],
        savedModes: [CGDirectDisplayID: CGDisplayMode],
        origin: CGPoint
    ) {
        let limit = spec.hiDPI ? 4096 : 8192
        guard (1...limit).contains(spec.width), (1...limit).contains(spec.height) else {
            throw PlatformError("Display dimensions must be between 1 and \(limit) pixels per side.")
        }
        guard !configuringVirtual else { throw PlatformError("A virtual display change is in progress.", status: 409) }
        let desktop = NSScreen.screens.compactMap(\.platformDisplayID).filter { $0 != monitor?.displayID }
        var bounds: [CGDirectDisplayID: CGRect] = [:]
        var savedModes: [CGDirectDisplayID: CGDisplayMode] = [:]
        var rightEdge: CGFloat = 0
        for pid in desktop {
            let rect = CGDisplayBounds(pid)
            bounds[pid] = rect
            if rect.maxX > rightEdge { rightEdge = rect.maxX }
            if let m = CGDisplayCopyDisplayMode(pid) { savedModes[pid] = m }
        }
        let origin = monitor.map { CGDisplayBounds($0.displayID).origin } ?? CGPoint(x: rightEdge, y: 0)
        guard let display = monitor ?? TVVirtualMonitor(name: "TailRemote Display"),
              display.configure(width: UInt(spec.width), height: UInt(spec.height), hiDPI: spec.hiDPI) else {
            throw PlatformError("macOS could not activate the requested virtual display mode.")
        }
        return (display, bounds, savedModes, origin)
    }

    @inline(never)
    private func extendDisplay(_ id: CGDirectDisplayID, origin: CGPoint, bounds: [CGDirectDisplayID: CGRect]) throws {
        var config: CGDisplayConfigRef?
        guard CGBeginDisplayConfiguration(&config) == .success else { throw PlatformError("Cannot configure displays.") }
        for other in onlineDisplays() where CGDisplayMirrorsDisplay(other) == id {
            CGConfigureDisplayMirrorOfDisplay(config, other, kCGNullDirectDisplay)
            if let position = bounds[other]?.origin {
                CGConfigureDisplayOrigin(config, other, Int32(position.x), Int32(position.y))
            }
        }
        CGConfigureDisplayMirrorOfDisplay(config, id, kCGNullDirectDisplay)
        CGConfigureDisplayOrigin(config, id, Int32(origin.x), Int32(origin.y))
        guard CGCompleteDisplayConfiguration(config, .forSession) == .success else {
            throw PlatformError("Could not extend the desktop onto the virtual display.")
        }
    }

    @inline(never)
    private func restoreSavedModes(_ savedModes: [CGDirectDisplayID: CGDisplayMode]) {
        for (pid, savedMode) in savedModes {
            if let current = CGDisplayCopyDisplayMode(pid),
               current.ioDisplayModeID != savedMode.ioDisplayModeID {
                _ = CGDisplaySetDisplayMode(pid, savedMode, nil)
            }
        }
    }

    private func apply(_ spec: VirtualSpec) async throws {
        let prepared = try prepareVirtualApply(spec)
        configuringVirtual = true
        defer { configuringVirtual = false }
        let display = prepared.display
        let id = display.displayID
        try extendDisplay(id, origin: prepared.origin, bounds: prepared.bounds)
        var mode = try await publishedMode(for: spec, on: id)
        if CGDisplayIsInMirrorSet(id) != 0 { try extendDisplay(id, origin: prepared.origin, bounds: prepared.bounds) }
        if CGDisplayCopyDisplayMode(id)?.ioDisplayModeID != mode.ioDisplayModeID {
            var lastResult: CGError = .success
            for attempt in 0..<5 {
                if attempt > 0 {
                    try await Task.sleep(nanoseconds: 100_000_000)
                    if CGDisplayIsInMirrorSet(id) != 0 { try extendDisplay(id, origin: prepared.origin, bounds: prepared.bounds) }
                    mode = try await publishedMode(for: spec, on: id)
                    if CGDisplayCopyDisplayMode(id)?.ioDisplayModeID == mode.ioDisplayModeID {
                        lastResult = .success
                        break
                    }
                }
                lastResult = CGDisplaySetDisplayMode(id, mode, nil)
                if lastResult == .success { break }
            }
            guard lastResult == .success else {
                throw PlatformError("macOS could not activate virtual display mode \(mode.ioDisplayModeID) (\(lastResult.rawValue)).")
            }
        }
        if CGDisplayIsInMirrorSet(id) != 0 { try extendDisplay(id, origin: prepared.origin, bounds: prepared.bounds) }
        restoreSavedModes(prepared.savedModes)
        monitor = display
    }

    private func onlineDisplays() -> [CGDirectDisplayID] {
        var count: UInt32 = 0
        guard CGGetOnlineDisplayList(0, nil, &count) == .success else { return [] }
        var ids = [CGDirectDisplayID](repeating: 0, count: Int(count))
        guard CGGetOnlineDisplayList(count, &ids, &count) == .success else { return [] }
        return Array(ids.prefix(Int(count)))
    }

    private func publishedMode(for spec: VirtualSpec, on id: CGDirectDisplayID) async throws -> CGDisplayMode {
        let scale = spec.hiDPI ? 2 : 1
        func lookup() -> CGDisplayMode? {
            PlatformDisplayMode.available(on: id).first {
                $0.width == spec.width && $0.height == spec.height &&
                $0.pixelWidth == spec.width * scale && $0.pixelHeight == spec.height * scale
            }
        }
        if let mode = lookup() { return mode }

        let (changes, continuation) = AsyncStream<Void>.makeStream(bufferingPolicy: .bufferingNewest(1))
        let observer = NotificationCenter.default.addObserver(forName: NSApplication.didChangeScreenParametersNotification,
                                                               object: nil, queue: .main) { _ in continuation.yield(()) }
        let timeout = Task {
            try? await Task.sleep(for: .seconds(3))
            continuation.finish()
        }
        defer {
            NotificationCenter.default.removeObserver(observer)
            timeout.cancel()
        }
        for await _ in changes {
            if let mode = lookup() { return mode }
        }
        if let mode = lookup() { return mode }
        let available = PlatformDisplayMode.available(on: id).map { "\($0.width)×\($0.height)@\($0.pixelWidth)" }
        throw PlatformError("macOS did not publish \(spec.width) × \(spec.height) at \(scale)×. Available modes: \(available.joined(separator: ", ")).")
    }

    private func save(_ next: Settings) throws {
        var root = SettingsStore.readDictionary(from: file)
        root["virtualDisplay"] = next.virtualDisplay?.dictionary
        root["originalModes"] = next.originalModes?.mapValues(\.dictionary)
        root["appliedModes"] = next.appliedModes?.mapValues(\.dictionary)
        try SettingsStore.writeDictionary(root, to: file)
        settings = next
    }

    private func stableID(_ id: CGDirectDisplayID) -> String? {
        if id == monitor?.displayID { return "virtual" }
        guard let uuid = CGDisplayCreateUUIDFromDisplayID(id)?.takeRetainedValue() else { return nil }
        return (CFUUIDCreateString(nil, uuid) as String).lowercased()
    }

    func resolve(_ id: String) -> CGDirectDisplayID? {
        if id == "main" { return CGMainDisplayID() }
        if id == "virtual" { return monitor?.displayID }
        return NSScreen.screens.compactMap(\.platformDisplayID).first { stableID($0) == id }
    }

    func match(_ id: CGDirectDisplayID, width: Int, height: Int, hiDPI: Bool) async throws {
        guard let key = stableID(id), let current = CGDisplayCopyDisplayMode(id) else {
            throw PlatformError("This display is unavailable.", status: 404)
        }
        guard width > 0, height > 0 else { throw PlatformError("The display size must be positive.", status: 400) }
        if id == monitor?.displayID {
            let scale = hiDPI ? 2 : 1
            if (width, height) == (current.width, current.height),
               current.pixelWidth == current.width * scale && current.pixelHeight == current.height * scale { return }
            let spec = VirtualSpec(width: width, height: height, hiDPI: hiDPI)
            try await apply(spec)
            var next = recordingOriginal(current, for: key)
            next.virtualDisplay = spec
            try save(next)
            return
        }

        guard let target = PlatformDisplayMode.matching(on: id, current: current, width: width, height: height, hiDPI: hiDPI) else {
            throw PlatformError("Unsupported display mode", status: 422)
        }
        if target.ioDisplayModeID == current.ioDisplayModeID { return }
        // The physical change lasts for the login session, including restarts.
        try save(recordingOriginal(current, applied: target, for: key))
        try PlatformDisplayMode.set(target, on: id)
    }

    private func recordingOriginal(_ mode: CGDisplayMode, applied: CGDisplayMode? = nil, for key: String) -> Settings {
        var next = settings
        var originals = next.originalModes ?? [:]
        if originals[key] == nil { originals[key] = PlatformDisplayMode(mode) }
        next.originalModes = originals
        if let applied {
            var appliedMap = next.appliedModes ?? [:]
            appliedMap[key] = PlatformDisplayMode(applied)
            next.appliedModes = appliedMap
        }
        return next
    }

    func restorePhysicalModes() async {
        guard let originals = settings.originalModes, !originals.isEmpty else { return }
        for key in originals.keys where key != "virtual" {
            if let id = resolve(key), id != monitor?.displayID {
                try? await restoreMode(id, onlyIfUnchanged: true)
            }
        }
    }

    func restoreMode(_ id: CGDirectDisplayID, onlyIfUnchanged: Bool = false) async throws {
        guard let key = stableID(id), let current = CGDisplayCopyDisplayMode(id) else {
            throw PlatformError("This display is unavailable.", status: 404)
        }
        guard let original = settings.originalModes?[key] else { return }
        if onlyIfUnchanged, let applied = settings.appliedModes?[key], !applied.matches(current) {
            var next = settings
            next.originalModes?[key] = nil
            next.appliedModes?[key] = nil
            try save(next)
            return
        }
        var restoredVirtual: VirtualSpec?
        if !original.matches(current) {
            if id == monitor?.displayID {
                let spec = VirtualSpec(width: original.width, height: original.height, hiDPI: original.pixelWidth > original.width)
                try await apply(spec)
                restoredVirtual = spec
            } else {
                guard let target = original.restored(from: PlatformDisplayMode.available(on: id)) else {
                    throw PlatformError("This display no longer offers its original mode.", status: 422)
                }
                try PlatformDisplayMode.set(target, on: id)
            }
        }
        var next = settings
        if let restoredVirtual { next.virtualDisplay = restoredVirtual }
        next.originalModes?[key] = nil
        next.appliedModes?[key] = nil
        try save(next)
    }

    func row(_ id: CGDirectDisplayID, name: String? = nil) -> [String: Any]? {
        guard let key = stableID(id), let mode = CGDisplayCopyDisplayMode(id) else { return nil }
        let virtual = id == monitor?.displayID
        let name = name ?? NSScreen.screens.first { $0.platformDisplayID == id }?.localizedName
        let swap = PlatformDisplayMode.swapsAxes(display: id, mode: mode)
        var info: [String: Any] = [
            "id": key, "name": name ?? (virtual ? "TailRemote Display" : "Display"),
            "width": swap ? mode.height : mode.width, "height": swap ? mode.width : mode.height,
            "pixelWidth": swap ? mode.pixelHeight : mode.pixelWidth,
            "pixelHeight": swap ? mode.pixelWidth : mode.pixelHeight, "refreshRate": mode.refreshRate,
            "primary": id == CGMainDisplayID(), "isVirtual": virtual,
            "canRestore": settings.originalModes?[key].map { !$0.matches(mode) } ?? false,
        ]
        if !virtual {
            info["modes"] = PlatformDisplayMode.compatibleModes(on: id, current: mode)
        }
        return info
    }

    func list() -> [[String: Any]] {
        var rows = NSScreen.screens.compactMap { screen in
            screen.platformDisplayID.flatMap { row($0, name: screen.localizedName) }
        }
        if let id = monitor?.displayID, !rows.contains(where: { $0["isVirtual"] as? Bool == true }), let pending = row(id) {
            rows.append(pending)
        }
        return rows
    }
}

private extension NSScreen {
    var platformDisplayID: CGDirectDisplayID? {
        (deviceDescription[NSDeviceDescriptionKey("NSScreenNumber")] as? NSNumber)?.uint32Value
    }
}

struct PlatformError: LocalizedError {
    var errorDescription: String?
    var status: Int
    init(_ message: String, status: Int = 500) { errorDescription = message; self.status = status }
}
