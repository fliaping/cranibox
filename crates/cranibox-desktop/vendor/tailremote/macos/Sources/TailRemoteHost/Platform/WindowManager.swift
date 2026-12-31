import AppKit
import ApplicationServices
import CoreGraphics
import Foundation

@_silgen_name("_AXUIElementGetWindow")
private func cbAXUIElementGetWindow(_ element: AXUIElement, _ out: UnsafeMutablePointer<CGWindowID>) -> AXError

/// [CraniBox] Cross-display window inspection and scheduling for multi-monitor /
/// extended-virtual-display workflows.
enum WindowManager {
    private static let ignoredOwners: Set<String> = [
        "Window Server",
        "Dock",
        "SystemUIServer",
        "Control Center",
        "Notification Center",
        "Spotlight",
        "Wallpaper",
        "AutoFill",
    ]

    struct WindowInfo {
        let id: CGWindowID
        let pid: pid_t
        let app: String
        let title: String
        let displayID: CGDirectDisplayID
        let displayKey: String
        let displayName: String
        let focused: Bool
        let bounds: CGRect

        var dictionary: [String: Any] {
            [
                "id": String(id),
                "app": app,
                "title": title,
                "displayId": displayKey,
                "displayName": displayName,
                "focused": focused,
            ]
        }
    }

    struct DisplayMeta: Sendable {
        let id: CGDirectDisplayID
        let key: String
        let name: String
        let bounds: CGRect
    }

    @HostActor
    static func displayMetas(displays: PlatformDisplays) -> [DisplayMeta] {
        let rows = displays.list()
        var result: [DisplayMeta] = []
        for row in rows {
            guard let key = row["id"] as? String,
                  let did = displays.resolve(key) else { continue }
            let name = (row["name"] as? String) ?? "Display"
            let bounds = CGDisplayBounds(did)
            if bounds.width > 0 && bounds.height > 0 {
                result.append(DisplayMeta(id: did, key: key, name: name, bounds: bounds))
            }
        }
        return result
    }

    private static func visibleBounds(for displayID: CGDirectDisplayID) -> CGRect? {
        let bounds = CGDisplayBounds(displayID)
        guard bounds.width > 0 && bounds.height > 0 else { return nil }
        // Leave top menu-bar margin (32pt on main display, 28pt on secondary) in Quartz top-left coordinates.
        let topInset: CGFloat = (displayID == CGMainDisplayID()) ? 32 : 28
        return CGRect(
            x: bounds.origin.x,
            y: bounds.origin.y + topInset,
            width: bounds.width,
            height: max(200, bounds.height - topInset)
        )
    }

    private static func bestDisplay(
        for rect: CGRect,
        in metas: [DisplayMeta]
    ) -> DisplayMeta? {
        let center = CGPoint(x: rect.midX, y: rect.midY)
        if let hit = metas.first(where: { $0.bounds.contains(center) }) {
            return hit
        }
        var best: DisplayMeta?
        var bestArea: CGFloat = 0
        for meta in metas {
            let inter = rect.intersection(meta.bounds)
            let area = inter.isNull ? 0 : inter.width * inter.height
            if area > bestArea {
                bestArea = area
                best = meta
            }
        }
        return best ?? metas.first
    }

    private static func axWindowTitle(pid: pid_t, windowID: CGWindowID) -> String? {
        guard AXIsProcessTrusted() else { return nil }
        let appEl = AXUIElementCreateApplication(pid)
        var raw: CFTypeRef?
        guard AXUIElementCopyAttributeValue(appEl, kAXWindowsAttribute as CFString, &raw) == .success,
              let list = raw as? [AXUIElement] else { return nil }
        for win in list {
            var wid: CGWindowID = 0
            if cbAXUIElementGetWindow(win, &wid) == .success, wid == windowID {
                var titleRef: CFTypeRef?
                if AXUIElementCopyAttributeValue(win, kAXTitleAttribute as CFString, &titleRef) == .success,
                   let title = titleRef as? String, !title.isEmpty {
                    return title
                }
                return nil
            }
        }
        return nil
    }

    @HostActor
    static func listWindows(displays: PlatformDisplays) -> [WindowInfo] {
        let metas = displayMetas(displays: displays)
        guard !metas.isEmpty else { return [] }
        let rawList = CGWindowListCopyWindowInfo(
            [.optionOnScreenOnly, .excludeDesktopElements],
            kCGNullWindowID
        ) as? [[String: Any]] ?? []

        let frontPID = NSWorkspace.shared.frontmostApplication?.processIdentifier
        let myPID = getpid()
        var frontFocusedWid: CGWindowID?
        if AXIsProcessTrusted(), let frontPID {
            let appEl = AXUIElementCreateApplication(frontPID)
            var focusedRef: CFTypeRef?
            if AXUIElementCopyAttributeValue(appEl, kAXFocusedWindowAttribute as CFString, &focusedRef) == .success,
               let focusedRef, CFGetTypeID(focusedRef) == AXUIElementGetTypeID() {
                var wid: CGWindowID = 0
                if cbAXUIElementGetWindow(focusedRef as! AXUIElement, &wid) == .success {
                    frontFocusedWid = wid
                }
            }
        }

        var results: [WindowInfo] = []
        var seen = Set<CGWindowID>()
        for entry in rawList {
            guard let layer = entry[kCGWindowLayer as String] as? Int, layer == 0,
                  let widNum = entry[kCGWindowNumber as String] as? NSNumber,
                  let pidNum = entry[kCGWindowOwnerPID as String] as? NSNumber,
                  let owner = entry[kCGWindowOwnerName as String] as? String,
                  !owner.isEmpty, !ignoredOwners.contains(owner) else { continue }
            let wid = CGWindowID(widNum.uint32Value)
            guard !seen.contains(wid) else { continue }

            let rawTitle = (entry[kCGWindowName as String] as? String) ?? ""
            if pidNum.int32Value == myPID && rawTitle == PrivacyScreen.curtainWindowTitle {
                continue
            }
            if let alpha = entry[kCGWindowAlpha as String] as? Double, alpha <= 0.01 {
                continue
            }
            guard let boundsDict = entry[kCGWindowBounds as String] as? NSDictionary,
                  let rect = CGRect(dictionaryRepresentation: boundsDict),
                  rect.width >= 120, rect.height >= 80 else { continue }

            guard let display = bestDisplay(for: rect, in: metas) else { continue }
            let pid = pid_t(pidNum.int32Value)
            var title = rawTitle.trimmingCharacters(in: .whitespacesAndNewlines)
            if title.isEmpty {
                title = axWindowTitle(pid: pid, windowID: wid) ?? ""
            }
            let focused = (frontFocusedWid != nil) ? (wid == frontFocusedWid) : (pid == frontPID && results.allSatisfy { !$0.focused })
            seen.insert(wid)
            results.append(WindowInfo(
                id: wid,
                pid: pid,
                app: owner,
                title: title.isEmpty ? owner : title,
                displayID: display.id,
                displayKey: display.key,
                displayName: display.name,
                focused: focused,
                bounds: rect
            ))
            if results.count >= 40 { break }
        }
        return results
    }

    @HostActor
    private static func placeAXWindow(
        _ window: AXUIElement,
        pid: pid_t,
        on targetDisplayID: CGDirectDisplayID,
        cascadeIndex: Int = 0,
        focus: Bool = true
    ) -> Bool {
        guard let visible = visibleBounds(for: targetDisplayID) else { return false }

        var sizeRef: CFTypeRef?
        var size = CGSize(width: min(1000, visible.width), height: min(700, visible.height))
        if AXUIElementCopyAttributeValue(window, kAXSizeAttribute as CFString, &sizeRef) == .success,
           let sizeRef, CFGetTypeID(sizeRef) == AXValueGetTypeID() {
            AXValueGetValue(sizeRef as! AXValue, .cgSize, &size)
        }

        // Clamp window size if larger than the target display's visible frame (e.g. moving from 4K to smaller virtual screen).
        let clampedW = min(size.width, max(320, visible.width - 16))
        let clampedH = min(size.height, max(240, visible.height - 16))
        let needsResize = abs(clampedW - size.width) > 2 || abs(clampedH - size.height) > 2
        if needsResize {
            var newSize = CGSize(width: clampedW, height: clampedH)
            if let sizeVal = AXValueCreate(.cgSize, &newSize) {
                _ = AXUIElementSetAttributeValue(window, kAXSizeAttribute as CFString, sizeVal)
            }
            size = newSize
        }

        let offset = CGFloat((cascadeIndex % 6) * 28)
        let maxX = visible.minX + max(0, visible.width - size.width)
        let maxY = visible.minY + max(0, visible.height - size.height)
        var point = CGPoint(
            x: min(maxX, visible.minX + max(0, (visible.width - size.width) / 2) + offset),
            y: min(maxY, visible.minY + max(0, (visible.height - size.height) / 2) + offset)
        )
        guard let posVal = AXValueCreate(.cgPoint, &point),
              AXUIElementSetAttributeValue(window, kAXPositionAttribute as CFString, posVal) == .success else {
            return false
        }
        // Re-apply size once after cross-DPI monitor transition so macOS doesn't keep old scaling dimensions.
        if needsResize {
            var newSize = size
            if let sizeVal = AXValueCreate(.cgSize, &newSize) {
                _ = AXUIElementSetAttributeValue(window, kAXSizeAttribute as CFString, sizeVal)
            }
        }
        if focus {
            _ = AXUIElementPerformAction(window, kAXRaiseAction as CFString)
            NSRunningApplication(processIdentifier: pid)?.activate(options: [.activateIgnoringOtherApps])
        }
        return true
    }

    @HostActor
    static func moveWindow(
        windowID: CGWindowID,
        targetDisplayID: CGDirectDisplayID,
        displays: PlatformDisplays,
        focus: Bool = true
    ) throws -> (moved: Int, app: String) {
        guard AXIsProcessTrusted() else {
            throw PlatformError("Accessibility permission is required to move windows.", status: 403)
        }
        let all = listWindows(displays: displays)
        guard let target = all.first(where: { $0.id == windowID }) else {
            throw PlatformError("Window not found.", status: 404)
        }
        let appEl = AXUIElementCreateApplication(target.pid)
        var raw: CFTypeRef?
        guard AXUIElementCopyAttributeValue(appEl, kAXWindowsAttribute as CFString, &raw) == .success,
              let list = raw as? [AXUIElement] else {
            throw PlatformError("Select a movable window.", status: 409)
        }
        for win in list {
            var wid: CGWindowID = 0
            if cbAXUIElementGetWindow(win, &wid) == .success, wid == windowID {
                if placeAXWindow(win, pid: target.pid, on: targetDisplayID, cascadeIndex: 0, focus: focus) {
                    return (1, target.app)
                }
                break
            }
        }
        throw PlatformError("Select a movable window.", status: 409)
    }

    @HostActor
    static func moveFocused(targetDisplayID: CGDirectDisplayID) throws -> (moved: Int, app: String) {
        guard AXIsProcessTrusted(), let app = NSWorkspace.shared.frontmostApplication else {
            throw PlatformError("Select a movable window.", status: 409)
        }
        let appEl = AXUIElementCreateApplication(app.processIdentifier)
        var focused: CFTypeRef?
        guard AXUIElementCopyAttributeValue(appEl, kAXFocusedWindowAttribute as CFString, &focused) == .success,
              let focused, CFGetTypeID(focused) == AXUIElementGetTypeID() else {
            throw PlatformError("Select a movable window.", status: 409)
        }
        guard placeAXWindow(focused as! AXUIElement, pid: app.processIdentifier, on: targetDisplayID, focus: true) else {
            throw PlatformError("Select a movable window.", status: 409)
        }
        return (1, app.localizedName ?? "Window")
    }

    @HostActor
    static func moveAllWindows(
        fromDisplayID: CGDirectDisplayID?,
        toDisplayID: CGDirectDisplayID,
        displays: PlatformDisplays
    ) throws -> (moved: Int, app: String) {
        guard AXIsProcessTrusted() else {
            throw PlatformError("Accessibility permission is required to move windows.", status: 403)
        }
        let all = listWindows(displays: displays)
        let candidates = all.filter { win in
            if win.displayID == toDisplayID { return false }
            if let fromDisplayID { return win.displayID == fromDisplayID }
            return true
        }
        var moved = 0
        var lastApp = ""
        for (idx, win) in candidates.enumerated() {
            let appEl = AXUIElementCreateApplication(win.pid)
            var raw: CFTypeRef?
            guard AXUIElementCopyAttributeValue(appEl, kAXWindowsAttribute as CFString, &raw) == .success,
                  let list = raw as? [AXUIElement] else { continue }
            for axWin in list {
                var wid: CGWindowID = 0
                if cbAXUIElementGetWindow(axWin, &wid) == .success, wid == win.id {
                    if placeAXWindow(axWin, pid: win.pid, on: toDisplayID, cascadeIndex: idx, focus: idx == 0) {
                        moved += 1
                        lastApp = win.app
                    }
                    break
                }
            }
        }
        return (moved, lastApp)
    }
}
