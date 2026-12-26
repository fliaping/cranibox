import AppKit
import Carbon

enum BinaryInputFrame: Equatable {
    case mouseMove(modifiers: UInt8, x: UInt16, y: UInt16, seq: UInt32)
    case mouseButton(down: Bool, modifiers: UInt8, button: UInt8, x: UInt16, y: UInt16, seq: UInt32)
    case wheel(modifiers: UInt8, isPixel: Bool, hasCoords: Bool, x: UInt16, y: UInt16, dx: Float, dy: Float)
    case key(down: Bool, modifiers: UInt8, isRepeat: Bool, code: String)

    static func decode(_ data: Data) -> BinaryInputFrame? {
        guard !data.isEmpty else { return nil }
        return data.withUnsafeBytes { raw -> BinaryInputFrame? in
            guard let base = raw.baseAddress?.assumingMemoryBound(to: UInt8.self) else { return nil }
            let count = raw.count
            let tag = base[0]
            switch tag {
            case 0x01:
                guard count == 10 else { return nil }
                let mods = base[1]
                let x = UInt16(base[2]) | (UInt16(base[3]) << 8)
                let y = UInt16(base[4]) | (UInt16(base[5]) << 8)
                let seq = UInt32(base[6])
                    | (UInt32(base[7]) << 8)
                    | (UInt32(base[8]) << 16)
                    | (UInt32(base[9]) << 24)
                return .mouseMove(modifiers: mods, x: x, y: y, seq: seq)
            case 0x02, 0x03:
                guard count == 11 else { return nil }
                let mods = base[1]
                let button = base[2]
                let x = UInt16(base[3]) | (UInt16(base[4]) << 8)
                let y = UInt16(base[5]) | (UInt16(base[6]) << 8)
                let seq = UInt32(base[7])
                    | (UInt32(base[8]) << 8)
                    | (UInt32(base[9]) << 16)
                    | (UInt32(base[10]) << 24)
                return .mouseButton(down: tag == 0x02, modifiers: mods, button: button, x: x, y: y, seq: seq)
            case 0x04:
                guard count == 15 else { return nil }
                let mods = base[1]
                let flags = base[2]
                let x = UInt16(base[3]) | (UInt16(base[4]) << 8)
                let y = UInt16(base[5]) | (UInt16(base[6]) << 8)
                let dxBits = UInt32(base[7])
                    | (UInt32(base[8]) << 8)
                    | (UInt32(base[9]) << 16)
                    | (UInt32(base[10]) << 24)
                let dyBits = UInt32(base[11])
                    | (UInt32(base[12]) << 8)
                    | (UInt32(base[13]) << 16)
                    | (UInt32(base[14]) << 24)
                let dx = Float(bitPattern: dxBits)
                let dy = Float(bitPattern: dyBits)
                guard dx.isFinite, dy.isFinite else { return nil }
                return .wheel(
                    modifiers: mods,
                    isPixel: (flags & 1) != 0,
                    hasCoords: (flags & 2) != 0,
                    x: x,
                    y: y,
                    dx: dx,
                    dy: dy
                )
            case 0x05, 0x06:
                guard count >= 4 else { return nil }
                let mods = base[1]
                let isRepeat = base[2] != 0
                let codeLen = Int(base[3])
                guard codeLen > 0, count == 4 + codeLen else { return nil }
                let codeBuf = UnsafeBufferPointer(start: base.advanced(by: 4), count: codeLen)
                guard let code = String(bytes: codeBuf, encoding: .utf8) else { return nil }
                return .key(down: tag == 0x05, modifiers: mods, isRepeat: isRepeat, code: code)
            default:
                return nil
            }
        }
    }
}

@HostActor
final class PlatformInputSession: NSObject {
    private let sessionID = UUID().uuidString
    private var display: CGDirectDisplayID
    private var bounds: CGRect
    private var keysDown: [CGKeyCode] = []
    private var buttonsDown: [Int64] = []
    private var pinchLocation: CGPoint?
    private var forwardedToDaemon = false
    private var lastPointerSeq: UInt32 = 0
    private var hasPointerSeq = false
    private var lastPointerLocation: CGPoint?
    private var lastClickButton: UInt8 = 0xFF
    private var lastClickTime: TimeInterval = 0
    private var lastClickPoint: CGPoint = .zero
    private var lastClickCount: Int64 = 1
    private let postEvent: (CGEvent) -> Void

    init(display: CGDirectDisplayID) {
        self.display = display
        bounds = CGDisplayBounds(display)
        postEvent = { $0.post(tap: .cghidEventTap) }
        super.init()
        NotificationCenter.default.addObserver(self, selector: #selector(updateBounds),
            name: NSApplication.didChangeScreenParametersNotification, object: nil)
    }

    init(bounds: CGRect, postEvent: @escaping (CGEvent) -> Void) {
        self.display = kCGNullDirectDisplay
        self.bounds = bounds
        self.postEvent = postEvent
        super.init()
    }

    @objc private func updateBounds(_ notification: Notification) {
        bounds = CGDisplayBounds(display)
    }

    func setDisplay(_ newDisplay: CGDirectDisplayID) {
        guard newDisplay != display else { return }
        releaseHeld()
        display = newDisplay
        bounds = CGDisplayBounds(newDisplay)
    }

    func releaseHeld() {
        if let pinchLocation { postMagnify(at: pinchLocation, phase: 4, amount: 0) }
        pinchLocation = nil
        for key in keysDown {
            let event = CGEvent(keyboardEventSource: nil, virtualKey: key, keyDown: false)
            if Self.modifierKeys.contains(key) { event?.type = .flagsChanged }
            event?.flags = []
            event?.post(tap: .cghidEventTap)
        }
        keysDown.removeAll()
        if !buttonsDown.isEmpty, let point = CGEvent(source: nil)?.location ?? lastPointerLocation {
            for buttonNumber in buttonsDown {
                let up: CGEventType = buttonNumber == 0 ? .leftMouseUp : buttonNumber == 1 ? .rightMouseUp : .otherMouseUp
                if let event = Self.makeMouseEvent(type: up, point: point, cgButtonNumber: buttonNumber) {
                    postEvent(event)
                }
            }
        }
        buttonsDown.removeAll()
        if forwardedToDaemon {
            forwardedToDaemon = false
            PrivilegedInputClient.shared.release(sessionID: sessionID)
        }
    }

    /// The session selects the display. Coordinates are normalized within its captured image.
    func handle(_ data: Data) {
        if IsSecureEventInputEnabled(),
           PrivilegedInputClient.shared.forward(sessionID: sessionID, display: display, data: data) {
            forwardedToDaemon = true
            return
        }
        handleDirect(data)
    }

    func handleDirect(_ data: Data) {
        guard let first = data.first else { return }
        if first != 0x7B {
            guard let frame = BinaryInputFrame.decode(data) else { return }
            handleBinary(frame)
            return
        }
        guard let message = try? JSONSerialization.jsonObject(with: data) as? [String: Any] else { return }
        switch message["type"] as? String {
        case "pointer":
            guard let point = point(from: message),
                  let action = message["action"] as? String else { return }
            let buttons = message["buttons"] as? Int ?? 0
            let seq = (message["seq"] as? Int).flatMap { $0 > 0 ? UInt32(truncatingIfNeeded: $0) : nil } ?? 0
            if seq != 0 {
                if action == "move" && hasPointerSeq && Int32(bitPattern: seq &- lastPointerSeq) <= 0 { return }
                if !hasPointerSeq || Int32(bitPattern: seq &- lastPointerSeq) > 0 {
                    lastPointerSeq = seq
                    hasPointerSeq = true
                }
            }
            lastPointerLocation = point
            let buttonNumber: Int64
            let type: CGEventType
            if action == "move" {
                if buttons & 1 != 0 { (buttonNumber, type) = (0, .leftMouseDragged) }
                else if buttons & 2 != 0 { (buttonNumber, type) = (1, .rightMouseDragged) }
                else if buttons & 4 != 0 { (buttonNumber, type) = (2, .otherMouseDragged) }
                else if buttons & 8 != 0 { (buttonNumber, type) = (3, .otherMouseDragged) }
                else if buttons & 16 != 0 { (buttonNumber, type) = (4, .otherMouseDragged) }
                else { (buttonNumber, type) = (0, .mouseMoved) }
            } else {
                guard action == "down" || action == "up",
                      let domButton = message["button"] as? Int,
                      let mapped = Self.cgButtonNumber(for: domButton) else { return }
                let down = action == "down"
                buttonNumber = mapped
                type = mapped == 0 ? (down ? .leftMouseDown : .leftMouseUp)
                     : mapped == 1 ? (down ? .rightMouseDown : .rightMouseUp)
                     : (down ? .otherMouseDown : .otherMouseUp)
            }
            guard let event = Self.makeMouseEvent(type: type, point: point, cgButtonNumber: buttonNumber) else { return }
            if action != "move" {
                if action == "down" {
                    if !buttonsDown.contains(buttonNumber) { buttonsDown.append(buttonNumber) }
                } else {
                    buttonsDown.removeAll { $0 == buttonNumber }
                }
                event.setIntegerValueField(.mouseEventClickState, value: Int64(message["clickCount"] as? Int ?? 1))
            }
            event.flags = flags(from: message)
            postEvent(event)

        case "magnify":
            guard let point = point(from: message),
                  let amount = message["amount"] as? Double, amount.isFinite else { return }
            switch message["phase"] as? String {
            case "begin":
                pinchLocation = point
                postMagnify(at: point, phase: 1, amount: 0)
            case "change" where pinchLocation != nil:
                pinchLocation = point
                postMagnify(at: point, phase: 2, amount: amount)
            case "end" where pinchLocation != nil:
                postMagnify(at: point, phase: 4, amount: 0)
                pinchLocation = nil
            default:
                return
            }

        case "wheel":
            guard let point = point(from: message),
                  let dx = message["dx"] as? Double, let dy = message["dy"] as? Double,
                  let event = CGEvent(scrollWheelEvent2Source: nil, units: .pixel, wheelCount: 2,
                                      wheel1: wheelDelta(dy), wheel2: wheelDelta(dx), wheel3: 0) else { return }
            event.location = point
            event.flags = flags(from: message)
            postEvent(event)

        case "key":
            guard let code = message["code"] as? String,
                  let action = message["action"] as? String, action == "down" || action == "up" else { return }
            postKey(
                code: code,
                down: action == "down",
                modifiers: message["modifiers"] as? Int ?? 0,
                isRepeat: message["repeat"] as? Bool == true
            )

        case "text":
            guard let text = message["text"] as? String else { return }
            for character in text {
                let units = Array(String(character).utf16)
                for down in [true, false] {
                    guard let event = CGEvent(keyboardEventSource: nil, virtualKey: 0, keyDown: down) else { return }
                    event.flags = []
                    event.keyboardSetUnicodeString(stringLength: units.count, unicodeString: units)
                    event.post(tap: .cghidEventTap)
                }
            }
        default:
            return
        }
    }

    private func handleBinary(_ frame: BinaryInputFrame) {
        switch frame {
        case .mouseMove(let mods, let xRaw, let yRaw, let seq):
            if seq != 0 {
                if hasPointerSeq && Int32(bitPattern: seq &- lastPointerSeq) <= 0 { return }
                lastPointerSeq = seq
                hasPointerSeq = true
            }
            guard let point = point(normalizedX: Double(xRaw) / 65535.0, normalizedY: Double(yRaw) / 65535.0) else { return }
            lastPointerLocation = point
            let buttonNumber: Int64
            let type: CGEventType
            if buttonsDown.contains(0) { (buttonNumber, type) = (0, .leftMouseDragged) }
            else if buttonsDown.contains(1) { (buttonNumber, type) = (1, .rightMouseDragged) }
            else if let other = buttonsDown.first(where: { $0 >= 2 }) { (buttonNumber, type) = (other, .otherMouseDragged) }
            else { (buttonNumber, type) = (0, .mouseMoved) }
            guard let event = Self.makeMouseEvent(type: type, point: point, cgButtonNumber: buttonNumber) else { return }
            event.flags = flags(fromBits: Int(mods))
            postEvent(event)

        case .mouseButton(let down, let mods, let buttonCode, let xRaw, let yRaw, let seq):
            if seq != 0 {
                if !hasPointerSeq || Int32(bitPattern: seq &- lastPointerSeq) > 0 {
                    lastPointerSeq = seq
                    hasPointerSeq = true
                }
            }
            guard let point = point(normalizedX: Double(xRaw) / 65535.0, normalizedY: Double(yRaw) / 65535.0) else { return }
            lastPointerLocation = point
            guard let buttonNumber = Self.cgButtonNumber(for: Int(buttonCode)) else { return }
            let type: CGEventType = buttonNumber == 0 ? (down ? .leftMouseDown : .leftMouseUp)
                                  : buttonNumber == 1 ? (down ? .rightMouseDown : .rightMouseUp)
                                  : (down ? .otherMouseDown : .otherMouseUp)
            if down {
                let now = ProcessInfo.processInfo.systemUptime
                let adjacent = hypot(point.x - lastClickPoint.x, point.y - lastClickPoint.y) < 5.0
                if buttonCode == lastClickButton && (now - lastClickTime) < 0.48 && adjacent {
                    lastClickCount = min(3, lastClickCount + 1)
                } else {
                    lastClickCount = 1
                }
                lastClickButton = buttonCode
                lastClickTime = now
                lastClickPoint = point
                if !buttonsDown.contains(buttonNumber) { buttonsDown.append(buttonNumber) }
            } else {
                buttonsDown.removeAll { $0 == buttonNumber }
            }
            guard let event = Self.makeMouseEvent(type: type, point: point, cgButtonNumber: buttonNumber) else { return }
            event.setIntegerValueField(.mouseEventClickState, value: lastClickCount)
            event.flags = flags(fromBits: Int(mods))
            postEvent(event)

        case .wheel(let mods, let isPixel, let hasCoords, let xRaw, let yRaw, let dx, let dy):
            let location: CGPoint?
            if hasCoords {
                guard let point = point(normalizedX: Double(xRaw) / 65535.0, normalizedY: Double(yRaw) / 65535.0) else { return }
                lastPointerLocation = point
                location = point
            } else {
                location = lastPointerLocation ?? CGEvent(source: nil)?.location
            }
            let units: CGScrollEventUnit = isPixel ? .pixel : .line
            guard let event = CGEvent(scrollWheelEvent2Source: nil, units: units, wheelCount: 2,
                                      wheel1: wheelDelta(Double(dy)), wheel2: wheelDelta(Double(dx)), wheel3: 0) else { return }
            if let location {
                event.location = location
            }
            event.flags = flags(fromBits: Int(mods))
            postEvent(event)

        case .key(let down, let mods, let isRepeat, let code):
            postKey(code: code, down: down, modifiers: Int(mods), isRepeat: isRepeat)
        }
    }

    private static func cgButtonNumber(for domButton: Int) -> Int64? {
        switch domButton {
        case 0: return 0
        case 1: return 2
        case 2: return 1
        case 3: return 3
        case 4: return 4
        default: return nil
        }
    }

    private static func makeMouseEvent(type: CGEventType, point: CGPoint, cgButtonNumber: Int64) -> CGEvent? {
        let button: CGMouseButton = cgButtonNumber == 0 ? .left : cgButtonNumber == 1 ? .right : .center
        guard let event = CGEvent(mouseEventSource: nil, mouseType: type, mouseCursorPosition: point, mouseButton: button) else { return nil }
        if cgButtonNumber >= 2 {
            event.setIntegerValueField(.mouseEventButtonNumber, value: cgButtonNumber)
        }
        return event
    }

    private func postKey(code: String, down: Bool, modifiers: Int, isRepeat: Bool) {
        guard let key = Self.keyCodes[code],
              let event = CGEvent(keyboardEventSource: nil, virtualKey: key, keyDown: down) else { return }
        if down {
            if !keysDown.contains(key) { keysDown.append(key) }
        } else {
            keysDown.removeAll { $0 == key }
        }
        if Self.modifierKeys.contains(key) { event.type = .flagsChanged }
        var eventFlags = flags(fromBits: modifiers)
        if let classification = Self.keyClassificationFlags[key] {
            eventFlags.formUnion(classification)
        }
        if keysDown.contains(Self.fnKeyCode) {
            eventFlags.insert(.maskSecondaryFn)
        }
        event.flags = eventFlags
        if isRepeat { event.setIntegerValueField(.keyboardEventAutorepeat, value: 1) }
        postEvent(event)
    }

    private func postMagnify(at point: CGPoint, phase: Int64, amount: Double) {
        // CoreGraphics gesture fields used by WebKit's macOS event tests.
        guard let event = CGEvent(source: nil) else { return }
        event.type = CGEventType(rawValue: 29)!
        event.location = point
        event.setIntegerValueField(CGEventField(rawValue: 110)!, value: 8)
        event.setIntegerValueField(CGEventField(rawValue: 132)!, value: phase)
        event.setDoubleValueField(CGEventField(rawValue: 113)!, value: amount)
        event.post(tap: .cghidEventTap)
    }

    private func point(normalizedX x: Double, normalizedY y: Double) -> CGPoint? {
        // Quartz takes global points with a top-left origin, even on a Retina screen.
        guard !bounds.isEmpty else { return nil }
        return CGPoint(x: bounds.minX + min(max(x, 0), 1) * (bounds.width - 1),
                       y: bounds.minY + min(max(y, 0), 1) * (bounds.height - 1))
    }

    private func point(from message: [String: Any]) -> CGPoint? {
        guard let x = message["x"] as? Double, let y = message["y"] as? Double else { return nil }
        return point(normalizedX: x, normalizedY: y)
    }

    private func wheelDelta(_ webDelta: Double) -> Int32 {
        // DOM deltas increase down/right. Quartz wheel deltas increase up/left.
        Int32(min(max(-webDelta.rounded(), Double(Int32.min)), Double(Int32.max)))
    }

    private func flags(fromBits bits: Int) -> CGEventFlags {
        var flags: CGEventFlags = []
        if bits & 1 != 0 { flags.insert(.maskShift) }
        if bits & 2 != 0 { flags.insert(.maskControl) }
        if bits & 4 != 0 { flags.insert(.maskAlternate) }
        if bits & 8 != 0 { flags.insert(.maskCommand) }
        if bits & 16 != 0 { flags.insert(.maskAlphaShift) }
        return flags
    }

    private func flags(from message: [String: Any]) -> CGEventFlags {
        flags(fromBits: message["modifiers"] as? Int ?? 0)
    }

    private static let fnKeyCode: CGKeyCode = 0x3F
    private static let modifierKeys: ClosedRange<CGKeyCode> = 0x36...0x3F
    private static let nativeKeyClassificationFlags: CGEventFlags = [
        .maskNumericPad,
        .maskHelp,
        .maskSecondaryFn,
    ]
    private static let keyClassificationFlags: [CGKeyCode: CGEventFlags] = {
        let source = CGEventSource(stateID: .privateState)
        var map: [CGKeyCode: CGEventFlags] = [:]
        for key in keyCodes.values where !modifierKeys.contains(key) && map[key] == nil {
            if let flags = CGEvent(keyboardEventSource: source, virtualKey: key, keyDown: true)?
                .flags.intersection(nativeKeyClassificationFlags),
               !flags.isEmpty {
                map[key] = flags
            }
        }
        return map
    }()

    // DOM physical key codes mapped to HIToolbox's virtual hardware codes (Events.h).
    private static let keyCodes: [String: CGKeyCode] = [
        "KeyA":0x00, "KeyS":0x01, "KeyD":0x02, "KeyF":0x03, "KeyH":0x04, "KeyG":0x05,
        "KeyZ":0x06, "KeyX":0x07, "KeyC":0x08, "KeyV":0x09, "IntlBackslash":0x0A,
        "KeyB":0x0B, "KeyQ":0x0C, "KeyW":0x0D, "KeyE":0x0E, "KeyR":0x0F, "KeyY":0x10,
        "KeyT":0x11, "Digit1":0x12, "Digit2":0x13, "Digit3":0x14, "Digit4":0x15,
        "Digit6":0x16, "Digit5":0x17, "Equal":0x18, "Digit9":0x19, "Digit7":0x1A,
        "Minus":0x1B, "Digit8":0x1C, "Digit0":0x1D, "BracketRight":0x1E, "KeyO":0x1F,
        "KeyU":0x20, "BracketLeft":0x21, "KeyI":0x22, "KeyP":0x23, "Enter":0x24,
        "KeyL":0x25, "KeyJ":0x26, "Quote":0x27, "KeyK":0x28, "Semicolon":0x29,
        "Backslash":0x2A, "Comma":0x2B, "Slash":0x2C, "KeyN":0x2D, "KeyM":0x2E,
        "Period":0x2F, "Tab":0x30, "Space":0x31, "Backquote":0x32, "Backspace":0x33,
        "Escape":0x35, "MetaRight":0x36, "MetaLeft":0x37, "ShiftLeft":0x38, "CapsLock":0x39,
        "AltLeft":0x3A, "ControlLeft":0x3B, "ShiftRight":0x3C, "AltRight":0x3D,
        "ControlRight":0x3E, "Fn":0x3F, "F17":0x40, "NumpadDecimal":0x41,
        "NumpadMultiply":0x43, "NumpadAdd":0x45, "NumLock":0x47, "AudioVolumeUp":0x48,
        "AudioVolumeDown":0x49, "AudioVolumeMute":0x4A, "NumpadDivide":0x4B,
        "NumpadEnter":0x4C, "NumpadSubtract":0x4E, "F18":0x4F, "F19":0x50,
        "NumpadEqual":0x51, "Numpad0":0x52, "Numpad1":0x53, "Numpad2":0x54,
        "Numpad3":0x55, "Numpad4":0x56, "Numpad5":0x57, "Numpad6":0x58,
        "Numpad7":0x59, "F20":0x5A, "Numpad8":0x5B, "Numpad9":0x5C, "IntlYen":0x5D,
        "IntlRo":0x5E, "NumpadComma":0x5F, "F5":0x60, "F6":0x61, "F7":0x62,
        "F3":0x63, "F8":0x64, "F9":0x65, "Lang2":0x66, "F11":0x67, "Lang1":0x68,
        "F13":0x69, "F16":0x6A, "F14":0x6B, "F10":0x6D, "F12":0x6F, "F15":0x71,
        "Insert":0x72, "Help":0x72, "Home":0x73, "PageUp":0x74, "Delete":0x75,
        "F4":0x76, "End":0x77, "F2":0x78, "PageDown":0x79, "F1":0x7A, "ArrowLeft":0x7B,
        "ArrowRight":0x7C, "ArrowDown":0x7D, "ArrowUp":0x7E,
    ]
}
