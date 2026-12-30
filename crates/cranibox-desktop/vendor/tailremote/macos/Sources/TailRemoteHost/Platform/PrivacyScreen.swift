import AppKit
import CoreGraphics
import Foundation

/// Full-screen black privacy curtain covering all physical macOS screens while a remote
/// viewer operates the host. ScreenCaptureKit excludes these windows via `currentExcludedWindowIDs()`
/// so the remote viewer continues seeing the real desktop, and `ignoresMouseEvents = true`
/// lets injected remote input pass straight through.
///
/// State snapshots (`currentEnabled()`, `currentExcludedWindowIDs()`) are lock-protected
/// and safe to call from any thread without hopping to `MainActor` (which avoids deadlocks
/// in headless test harnesses where no Cocoa main runloop is pumping).
final class PrivacyScreen: @unchecked Sendable {
    static let shared = PrivacyScreen()

    private let stateLock = NSLock()
    private var enabledSnapshot: Bool = false
    private var excludedIDsSnapshot: Set<CGWindowID> = []

    // Main-actor-only UI state.
    private var windows: [NSWindow] = []
    private var screenObserver: NSObjectProtocol?
    private var keyMonitor: Any?
    private var recentEscapeTimes: [TimeInterval] = []
    private var externalDisableHandler: (@Sendable () -> Void)?

    private init() {}

    func currentEnabled() -> Bool {
        stateLock.lock()
        defer { stateLock.unlock() }
        return enabledSnapshot
    }

    func currentExcludedWindowIDs() -> Set<CGWindowID> {
        stateLock.lock()
        defer { stateLock.unlock() }
        return excludedIDsSnapshot
    }

    func setExternalDisableHandler(_ handler: (@Sendable () -> Void)?) {
        stateLock.lock()
        externalDisableHandler = handler
        stateLock.unlock()
    }

    /// Toggles the privacy curtain on the main queue with a bounded wait so callers never
    /// deadlock if the process has no active Cocoa main runloop.
    func setEnabled(_ enabled: Bool) async throws {
        if !enabled && !currentEnabled() {
            return
        }
        try await runOnMainWithTimeout(seconds: 2.0) { [self] in
            self.applyOnMain(enabled)
        }
    }

    private func runOnMainWithTimeout(seconds: Double, _ work: @escaping @Sendable () -> Void) async throws {
        if Thread.isMainThread {
            work()
            return
        }
        let finished = try await withCheckedThrowingContinuation { (cont: CheckedContinuation<Bool, Error>) in
            let lock = NSLock()
            var resumed = false
            func finish(_ value: Bool) {
                lock.lock()
                let shouldResume = !resumed
                resumed = true
                lock.unlock()
                if shouldResume { cont.resume(returning: value) }
            }
            DispatchQueue.main.async {
                work()
                finish(true)
            }
            DispatchQueue.global(qos: .userInitiated).asyncAfter(deadline: .now() + seconds) {
                finish(false)
            }
        }
        if !finished {
            throw PlatformError("Privacy screen requires an active desktop UI loop.", status: 503)
        }
    }

    private func applyOnMain(_ enabled: Bool) {
        let wasEnabled = currentEnabled()
        if enabled == wasEnabled {
            if enabled { rebuildWindowsOnMain() }
            return
        }
        if enabled {
            setEnabledSnapshot(true)
            rebuildWindowsOnMain()
            installObserversOnMain()
        } else {
            setEnabledSnapshot(false)
            removeObserversOnMain()
            closeWindowsOnMain()
        }
    }

    private func setEnabledSnapshot(_ value: Bool) {
        stateLock.lock()
        enabledSnapshot = value
        stateLock.unlock()
    }

    private func updateExcludedIDsSnapshot(_ ids: Set<CGWindowID>) {
        stateLock.lock()
        excludedIDsSnapshot = ids
        stateLock.unlock()
    }

    private func rebuildWindowsOnMain() {
        closeWindowsOnMain()
        guard currentEnabled() else { return }
        _ = NSApplication.shared
        let screens = NSScreen.screens
        guard !screens.isEmpty else { return }
        let curtainLevel = NSWindow.Level(rawValue: Int(CGShieldingWindowLevel()) + 1)
        var created: [NSWindow] = []
        var ids = Set<CGWindowID>()
        created.reserveCapacity(screens.count)
        for screen in screens {
            let window = NSWindow(
                contentRect: screen.frame,
                styleMask: [.borderless],
                backing: .buffered,
                defer: false,
                screen: screen
            )
            window.setFrame(screen.frame, display: true)
            window.backgroundColor = .black
            window.isOpaque = true
            window.hasShadow = false
            window.level = curtainLevel
            window.collectionBehavior = [.canJoinAllSpaces, .fullScreenAuxiliary, .stationary, .ignoresCycle]
            window.ignoresMouseEvents = true
            window.isReleasedWhenClosed = false
            window.hidesOnDeactivate = false
            window.sharingType = .none
            window.orderFrontRegardless()
            if window.windowNumber > 0 {
                ids.insert(CGWindowID(window.windowNumber))
            }
            created.append(window)
        }
        windows = created
        updateExcludedIDsSnapshot(ids)
    }

    private func closeWindowsOnMain() {
        let current = windows
        windows = []
        updateExcludedIDsSnapshot([])
        for window in current {
            window.orderOut(nil)
            window.close()
        }
    }

    private func installObserversOnMain() {
        if screenObserver == nil {
            screenObserver = NotificationCenter.default.addObserver(
                forName: NSApplication.didChangeScreenParametersNotification,
                object: nil,
                queue: .main
            ) { [weak self] _ in
                guard let self, self.currentEnabled() else { return }
                self.rebuildWindowsOnMain()
            }
        }
        if keyMonitor == nil {
            recentEscapeTimes.removeAll()
            keyMonitor = NSEvent.addGlobalMonitorForEvents(matching: .keyDown) { [weak self] event in
                // Local emergency exit: Ctrl + Option + Escape, or pressing Escape 3 times within 1.5s.
                guard event.keyCode == 53 else { return }
                let flags = event.modifierFlags.intersection([.control, .option, .command])
                let chordExit = flags.contains([.control, .option])
                DispatchQueue.main.async {
                    guard let self, self.currentEnabled() else { return }
                    if chordExit {
                        self.triggerExternalDisableOnMain()
                        return
                    }
                    let now = ProcessInfo.processInfo.systemUptime
                    self.recentEscapeTimes.append(now)
                    self.recentEscapeTimes.removeAll { now - $0 > 1.5 }
                    if self.recentEscapeTimes.count >= 3 {
                        self.recentEscapeTimes.removeAll()
                        self.triggerExternalDisableOnMain()
                    }
                }
            }
        }
    }

    private func triggerExternalDisableOnMain() {
        applyOnMain(false)
        stateLock.lock()
        let handler = externalDisableHandler
        stateLock.unlock()
        handler?()
    }

    private func removeObserversOnMain() {
        if let observer = screenObserver {
            NotificationCenter.default.removeObserver(observer)
            screenObserver = nil
        }
        if let monitor = keyMonitor {
            NSEvent.removeMonitor(monitor)
            keyMonitor = nil
        }
        recentEscapeTimes.removeAll()
    }
}
