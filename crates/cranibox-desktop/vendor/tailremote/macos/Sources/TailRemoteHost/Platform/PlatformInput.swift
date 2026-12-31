import AppKit
import Carbon

enum BinaryInputFrame: Equatable {
    case mouseMove(modifiers: UInt8, x: UInt16, y: UInt16, seq: UInt32)
    case mouseButton(down: Bool, modifiers: UInt8, button: UInt8, x: UInt16, y: UInt16, seq: UInt32)
    case wheel(modifiers: UInt8, isPixel: Bool, hasCoords: Bool, x: UInt16, y: UInt16, dx: Float, dy: Float)
    case key(down: Bool, modifiers: UInt8, isRepeat: Bool, code: String)
    case text(String)
    case magnify(phase: UInt8, hasPos: Bool, x: UInt16, y: UInt16, amount: Float)
    case pen(BinaryPenFrame)

    @inline(__always)
    private static func readU16(_ base: UnsafePointer<UInt8>, _ off: Int) -> UInt16 {
        UInt16(base[off]) | (UInt16(base[off + 1]) << 8)
    }

    @inline(__always)
    private static func readU32(_ base: UnsafePointer<UInt8>, _ off: Int) -> UInt32 {
        UInt32(base[off]) | (UInt32(base[off + 1]) << 8) | (UInt32(base[off + 2]) << 16) | (UInt32(base[off + 3]) << 24)
    }

    static func decode(_ data: Data) -> BinaryInputFrame? {
        data.withUnsafeBytes { decode($0) }
    }

    static func decode(_ raw: UnsafeRawBufferPointer) -> BinaryInputFrame? {
        guard !raw.isEmpty else { return nil }
        guard let base = raw.baseAddress?.assumingMemoryBound(to: UInt8.self) else { return nil }
        let count = raw.count
        let tag = base[0]
        switch tag {
        case 0x01:
            guard count == 10 else { return nil }
            return .mouseMove(modifiers: base[1], x: readU16(base, 2), y: readU16(base, 4), seq: readU32(base, 6))
        case 0x02, 0x03:
            guard count == 11 else { return nil }
            return .mouseButton(
                down: tag == 0x02, modifiers: base[1], button: base[2],
                x: readU16(base, 3), y: readU16(base, 5), seq: readU32(base, 7)
            )
        case 0x04:
            guard count == 15 else { return nil }
            let mods = base[1]
            let flags = base[2]
            let dx = Float(bitPattern: readU32(base, 7))
            let dy = Float(bitPattern: readU32(base, 11))
            guard dx.isFinite, dy.isFinite else { return nil }
            return .wheel(
                modifiers: mods, isPixel: (flags & 1) != 0, hasCoords: (flags & 2) != 0,
                x: readU16(base, 3), y: readU16(base, 5), dx: dx, dy: dy
            )
        case 0x05, 0x06:
            guard count >= 4 else { return nil }
            let codeLen = Int(base[3])
            guard codeLen > 0, count == 4 + codeLen else { return nil }
            let codeBuf = UnsafeBufferPointer(start: base.advanced(by: 4), count: codeLen)
            guard let code = String(bytes: codeBuf, encoding: .utf8) else { return nil }
            return .key(down: tag == 0x05, modifiers: base[1], isRepeat: base[2] != 0, code: code)
        case 0x07:
            guard count >= 3 else { return nil }
            let byteLen = Int(readU16(base, 1))
            guard byteLen > 0, count >= 3 + byteLen else { return nil }
            let textBuf = UnsafeBufferPointer(start: base.advanced(by: 3), count: byteLen)
            guard let text = String(bytes: textBuf, encoding: .utf8) else { return nil }
            return .text(text)
        case 0x08:
            guard count == 11 else { return nil }
            let phase = base[1]
            guard phase <= 2 else { return nil }
            let amount = Float(bitPattern: readU32(base, 7))
            guard amount.isFinite else { return nil }
            return .magnify(
                phase: phase, hasPos: (base[2] & 1) != 0,
                x: readU16(base, 3), y: readU16(base, 5), amount: amount
            )
        case 0x09:
            return BinaryPenFrame.decode(raw).map(BinaryInputFrame.pen)
        default:
            return nil
        }
    }
}

final class PlatformInputSession: NSObject, @unchecked Sendable {
    private static let queueKey = DispatchSpecificKey<Bool>()
    private static let queue: DispatchQueue = {
        let queue = DispatchQueue(label: "com.reddawn.tailremote.input", qos: .userInteractive)
        queue.setSpecific(key: queueKey, value: true)
        return queue
    }()
    static func perform<T>(_ body: () -> T) -> T {
        if DispatchQueue.getSpecific(key: queueKey) == true { return body() }
        return queue.sync(execute: body)
    }
    static func enqueue(_ body: @escaping @Sendable () -> Void) {
        queue.async(execute: body)
    }
    var onTextFocus: (@Sendable (Data) -> Void)?
    private let textFocus = TextFocusProbe()
    private let stopLock = NSLock()
    private var _stopped = false
    var stopped: Bool {
        get { stopLock.withLock { _stopped } }
        set { stopLock.withLock { _stopped = newValue } }
    }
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
    private var wheelAccX: Double = 0
    private var wheelAccY: Double = 0
    private var lastWheelIsPixel: Bool?
    private let stylus: PlatformStylusState
    let postEvent: (CGEvent) -> Void
    var isSecureEventInputEnabled: () -> Bool = { IsSecureEventInputEnabled() }
    var forwardPrivilegedInput: (String, CGDirectDisplayID, Data, (() -> Void)?) -> Bool = {
        PrivilegedInputClient.shared.forward(sessionID: $0, display: $1, data: $2, willSend: $3)
    }
    var releasePrivilegedInput: (String) -> Void = {
        PrivilegedInputClient.shared.release(sessionID: $0)
    }
    var currentDisplayID: CGDirectDisplayID { Self.perform { display } }

    init(display: CGDirectDisplayID) {
        self.display = display
        bounds = CGDisplayBounds(display)
        stylus = PlatformStylusState(queue: Self.queue)
        postEvent = { event in
            if PrivacyScreen.shared.isHidingCursor() {
                switch event.type {
                case .mouseMoved, .leftMouseDragged, .rightMouseDragged, .otherMouseDragged,
                     .leftMouseDown, .leftMouseUp, .rightMouseDown, .rightMouseUp,
                     .otherMouseDown, .otherMouseUp:
                    // Avoid .cghidEventTap for synthetic pointer events while privacy screen
                    // is hiding the cursor: HID mouse events trigger macOS WindowServer's
                    // automatic cursor-unhide, making the physical pointer reappear on every move.
                    CGWarpMouseCursorPosition(event.location)
                    if let source = CGEventSource(stateID: .combinedSessionState) {
                        source.localEventsSuppressionInterval = 0.0
                    }
                    event.post(tap: .cgSessionEventTap)
                    return
                default:
                    break
                }
            }
            event.post(tap: .cghidEventTap)
        }
        super.init()
        stylus.modifierFlagsProvider = { [weak self] in self?.activeModifierFlags() ?? [] }
        Self.primeKeyboardLayoutSnapshot()
        NotificationCenter.default.addObserver(self, selector: #selector(updateBounds),
            name: NSApplication.didChangeScreenParametersNotification, object: nil)
    }

    init(bounds: CGRect, stylusTimeoutNs: UInt64 = 1_500_000_000, postEvent: @escaping (CGEvent) -> Void) {
        self.display = kCGNullDirectDisplay
        self.bounds = bounds
        self.stylus = PlatformStylusState(queue: Self.queue, inactivityTimeoutNs: stylusTimeoutNs)
        self.postEvent = postEvent
        super.init()
        stylus.modifierFlagsProvider = { [weak self] in self?.activeModifierFlags() ?? [] }
    }

    @objc private func updateBounds(_ notification: Notification) {
        Self.queue.async { [self] in
            textFocus.cancel()
            bounds = CGDisplayBounds(display)
        }
    }

    func setDisplay(_ newDisplay: CGDirectDisplayID) {
        Self.queue.async { [self] in
            guard !stopped, newDisplay != display else { return }
            textFocus.cancel()
            releaseHeldOnQueue()
            display = newDisplay
            bounds = CGDisplayBounds(newDisplay)
        }
    }

    func stop() {
        Self.queue.async { [self] in
            textFocus.cancel()
            stopped = true
            releaseHeldOnQueue()
        }
    }

    func releaseHeld() {
        Self.perform { releaseHeldOnQueue() }
    }

    private func releaseHeldOnQueue() {
        if let pinchLocation { postMagnify(at: pinchLocation, phase: 4, amount: 0) }
        pinchLocation = nil
        for key in keysDown {
            let event = CGEvent(keyboardEventSource: nil, virtualKey: key, keyDown: false)
            if Self.modifierKeys.contains(key) { event?.type = .flagsChanged }
            event?.flags = []
            if let event { postEvent(event) }
        }
        keysDown.removeAll()
        if !buttonsDown.isEmpty, let point = CGEvent(source: nil)?.location ?? lastPointerLocation {
            for buttonNumber in buttonsDown {
                let up: CGEventType = buttonNumber == 0 ? .leftMouseUp : buttonNumber == 1 ? .rightMouseUp : .otherMouseUp
                if let event = Self.makeMouseEvent(type: up, point: point, cgButtonNumber: buttonNumber) {
                    event.flags = []
                    postEvent(event)
                }
            }
        }
        buttonsDown.removeAll()
        stylus.release(fallbackLocation: CGEvent(source: nil)?.location ?? lastPointerLocation, postEvent: postEvent)
        wheelAccX = 0
        wheelAccY = 0
        lastWheelIsPixel = nil
        if forwardedToDaemon {
            forwardedToDaemon = false
            releasePrivilegedInput(sessionID)
        }
    }

    /// The session selects the display. Coordinates are normalized within its captured image.
    func handle(_ data: Data) {
        data.withUnsafeBytes { handle($0) }
    }

    func handle(_ bytes: UnsafeRawBufferPointer) {
        Self.perform {
            guard !stopped else { return }
            let frame = BinaryInputFrame.decode(bytes)
            if let frame, case .key(_, _, _, "HangulMode") = frame {
                handleBinary(frame)
                return
            }
            if isSecureEventInputEnabled(),
               forwardPrivilegedInput(sessionID, display, Data(bytes), {
                   self.stylus.leaveProximity(
                       fallbackLocation: self.lastPointerLocation,
                       modifierFlags: self.activeModifierFlags(),
                       postEvent: self.postEvent
                   )
               }) {
                forwardedToDaemon = true
                if let frame, let completion = onTextFocus {
                    switch frame {
                    case .mouseButton(let down, _, let button, _, _, _) where !down && button == 0:
                        textFocus.request(bounds: bounds, completion: completion)
                    case .pen(let pen) where pen.phase == .up:
                        textFocus.request(bounds: bounds, completion: completion)
                    default:
                        break
                    }
                }
                return
            }
            if forwardedToDaemon {
                forwardedToDaemon = false
                releasePrivilegedInput(sessionID)
            }
            guard let frame else { return }
            handleBinary(frame)
        }
    }

    func handleDirect(_ data: Data) {
        Self.perform {
            guard !stopped, let frame = BinaryInputFrame.decode(data) else { return }
            handleBinary(frame)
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
            guard !stylus.isInContact else { return }
            let nx = Double(xRaw) / 65535.0
            let ny = Double(yRaw) / 65535.0
            guard let point = point(normalizedX: nx, normalizedY: ny) else { return }
            stylus.leaveProximity(
                fallbackLocation: point,
                modifierFlags: activeModifierFlags(),
                postEvent: postEvent
            )
            let previousLocation = lastPointerLocation
            let buttonNumber: Int64
            let type: CGEventType
            if buttonsDown.contains(0) { (buttonNumber, type) = (0, .leftMouseDragged) }
            else if buttonsDown.contains(1) { (buttonNumber, type) = (1, .rightMouseDragged) }
            else if let other = buttonsDown.first(where: { $0 >= 2 }) { (buttonNumber, type) = (other, .otherMouseDragged) }
            else { (buttonNumber, type) = (0, .mouseMoved) }
            let eventPoint: CGPoint
            let deltaX: Int64
            let deltaY: Int64
            if type == .mouseMoved {
                let resolved = Self.resolvePointerMove(
                    point: point,
                    normalizedX: nx,
                    normalizedY: ny,
                    previous: previousLocation,
                    bounds: bounds
                )
                eventPoint = resolved.point
                deltaX = resolved.deltaX
                deltaY = resolved.deltaY
            } else {
                eventPoint = point
                deltaX = 0
                deltaY = 0
            }
            lastPointerLocation = eventPoint
            guard let event = Self.makeMouseEvent(
                type: type,
                point: eventPoint,
                cgButtonNumber: buttonNumber,
                deltaX: deltaX,
                deltaY: deltaY
            ) else { return }
            event.flags = flags(fromBits: Int(mods))
            postEvent(event)

        case .mouseButton(let down, let mods, let buttonCode, let xRaw, let yRaw, let seq):
            if seq != 0 {
                if !hasPointerSeq || Int32(bitPattern: seq &- lastPointerSeq) > 0 {
                    lastPointerSeq = seq
                    hasPointerSeq = true
                }
            }
            let nx = Double(xRaw) / 65535.0
            let ny = Double(yRaw) / 65535.0
            guard let point = point(normalizedX: nx, normalizedY: ny) else { return }
            lastPointerLocation = point
            guard let buttonNumber = Self.cgButtonNumber(for: Int(buttonCode)) else { return }
            stylus.leaveProximity(
                fallbackLocation: point,
                modifierFlags: activeModifierFlags(),
                postEvent: postEvent
            )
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
            if !down, buttonNumber == 0, let completion = onTextFocus {
                textFocus.request(bounds: bounds, completion: completion)
            }

        case .wheel(let mods, let isPixel, let hasCoords, let xRaw, let yRaw, let dx, let dy):
            let location: CGPoint?
            if hasCoords {
                let nx = Double(xRaw) / 65535.0
                let ny = Double(yRaw) / 65535.0
                guard let point = point(normalizedX: nx, normalizedY: ny) else { return }
                lastPointerLocation = point
                location = point
            } else {
                location = lastPointerLocation ?? CGEvent(source: nil)?.location
            }
            if lastWheelIsPixel != isPixel {
                wheelAccX = 0
                wheelAccY = 0
                lastWheelIsPixel = isPixel
            }
            let wheel1 = Self.stepWheelAxis(&wheelAccY, delta: -Double(dy))
            let wheel2 = Self.stepWheelAxis(&wheelAccX, delta: -Double(dx))
            guard wheel1 != 0 || wheel2 != 0 else { return }
            stylus.leaveProximity(
                fallbackLocation: location,
                modifierFlags: activeModifierFlags(),
                postEvent: postEvent
            )
            let units: CGScrollEventUnit = isPixel ? .pixel : .line
            guard let event = CGEvent(scrollWheelEvent2Source: nil, units: units, wheelCount: 2,
                                      wheel1: wheel1, wheel2: wheel2, wheel3: 0) else { return }
            if let location {
                event.location = location
            }
            event.flags = flags(fromBits: Int(mods))
            postEvent(event)

        case .key(let down, let mods, let isRepeat, let code):
            postKey(code: code, down: down, modifiers: Int(mods), isRepeat: isRepeat)

        case .text(let text):
            postText(text)

        case .magnify(let phase, let hasPos, let xRaw, let yRaw, let amount):
            let location: CGPoint
            if hasPos {
                let nx = Double(xRaw) / 65535.0
                let ny = Double(yRaw) / 65535.0
                guard let pt = point(normalizedX: nx, normalizedY: ny) else { return }
                location = pt
            } else {
                guard let pt = pinchLocation ?? lastPointerLocation ?? CGEvent(source: nil)?.location else { return }
                location = pt
            }
            switch phase {
            case 0:
                stylus.leaveProximity(
                    fallbackLocation: location,
                    modifierFlags: activeModifierFlags(),
                    postEvent: postEvent
                )
                pinchLocation = location
                postMagnify(at: location, phase: 1, amount: 0)
            case 1 where pinchLocation != nil:
                stylus.leaveProximity(
                    fallbackLocation: location,
                    modifierFlags: activeModifierFlags(),
                    postEvent: postEvent
                )
                pinchLocation = location
                postMagnify(at: location, phase: 2, amount: Double(amount))
            case 2 where pinchLocation != nil:
                stylus.leaveProximity(
                    fallbackLocation: location,
                    modifierFlags: activeModifierFlags(),
                    postEvent: postEvent
                )
                postMagnify(at: location, phase: 4, amount: 0)
                pinchLocation = nil
            default:
                return
            }

        case .pen(let pen):
            let nx = Double(pen.x) / 65535.0
            let ny = Double(pen.y) / 65535.0
            guard let pt = point(normalizedX: nx, normalizedY: ny) else { return }
            lastPointerLocation = pt
            if stylus.handle(
                pen,
                point: pt,
                modifierFlags: activeModifierFlags(),
                postEvent: postEvent
            ), pen.phase == .up, let completion = onTextFocus {
                textFocus.request(bounds: bounds, completion: completion)
            }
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

    static func resolvePointerMove(
        point: CGPoint,
        normalizedX: Double,
        normalizedY: Double,
        previous: CGPoint?,
        bounds: CGRect
    ) -> (point: CGPoint, deltaX: Int64, deltaY: Int64) {
        var resolved = point
        let atLeft = !bounds.isEmpty && normalizedX <= 0
        let atRight = !bounds.isEmpty && !atLeft && normalizedX >= 1
        let atBottom = !bounds.isEmpty && normalizedY >= 1
        if atLeft {
            resolved.x = bounds.minX
        } else if atRight {
            resolved.x = bounds.maxX - 1
        }
        if atBottom {
            resolved.y = bounds.maxY - 1
        }
        var dx: Int64 = previous.map { Int64((resolved.x - $0.x).rounded()) } ?? 0
        var dy: Int64 = previous.map { Int64((resolved.y - $0.y).rounded()) } ?? 0
        if atLeft {
            dx = min(dx, -4)
        } else if atRight {
            dx = max(dx, 4)
        }
        if atBottom {
            dy = max(dy, 4)
        }
        return (resolved, dx, dy)
    }

    private static func makeMouseEvent(
        type: CGEventType,
        point: CGPoint,
        cgButtonNumber: Int64,
        deltaX: Int64 = 0,
        deltaY: Int64 = 0
    ) -> CGEvent? {
        let button: CGMouseButton = cgButtonNumber == 0 ? .left : cgButtonNumber == 1 ? .right : .center
        guard let event = CGEvent(mouseEventSource: nil, mouseType: type, mouseCursorPosition: point, mouseButton: button) else { return nil }
        if cgButtonNumber >= 2 {
            event.setIntegerValueField(.mouseEventButtonNumber, value: cgButtonNumber)
        }
        if deltaX != 0 {
            event.setIntegerValueField(.mouseEventDeltaX, value: deltaX)
        }
        if deltaY != 0 {
            event.setIntegerValueField(.mouseEventDeltaY, value: deltaY)
        }
        return event
    }

    private func postKey(code: String, down: Bool, modifiers: Int, isRepeat: Bool) {
        if code == "HangulMode" {
            if down && !isRepeat {
                toggleKoreanInputSource()
            }
            return
        }
        guard let key = Self.keyCodes[code],
              let event = CGEvent(keyboardEventSource: nil, virtualKey: key, keyDown: down) else { return }
        if down {
            if !keysDown.contains(key) { keysDown.append(key) }
        } else {
            keysDown.removeAll { $0 == key }
        }
        if Self.modifierKeys.contains(key) { event.type = .flagsChanged }
        let extra: CGEventFlags = down ? (Self.sideModifiers[key]?.generic ?? []) : []
        var eventFlags = flags(fromBits: modifiers, extra: extra)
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

    struct TextKeyStroke: Equatable {
        let keyCode: CGKeyCode
        let flags: CGEventFlags
    }

    private func postText(_ text: String) {
        let layoutMap = Self.currentKeyboardLayoutASCIIMap()
        for character in text {
            if let stroke = Self.resolveASCIITextKeyStroke(for: character, layoutMap: layoutMap) {
                for down in [true, false] {
                    guard let event = CGEvent(keyboardEventSource: nil, virtualKey: stroke.keyCode, keyDown: down) else { return }
                    event.flags = stroke.flags
                    postEvent(event)
                }
            } else {
                let units = Array(String(character).utf16)
                for down in [true, false] {
                    guard let event = CGEvent(keyboardEventSource: nil, virtualKey: 0, keyDown: down) else { return }
                    event.flags = []
                    event.keyboardSetUnicodeString(stringLength: units.count, unicodeString: units)
                    postEvent(event)
                }
            }
        }
    }

    static func resolveASCIITextKeyStroke(
        for character: Character,
        layoutMap: [UInt16: TextKeyStroke]? = nil
    ) -> TextKeyStroke? {
        if character == "\n" || character == "\r" || character == "\r\n" {
            return TextKeyStroke(keyCode: 0x24, flags: [])
        }
        if character == "\t" {
            return TextKeyStroke(keyCode: 0x30, flags: [])
        }
        let scalars = character.unicodeScalars
        guard scalars.count == 1, let scalar = scalars.first,
              scalar.value >= 0x20, scalar.value <= 0x7E else {
            return nil
        }
        let utf16 = UInt16(scalar.value)
        if let layoutMap, let mapped = layoutMap[utf16] {
            return mapped
        }
        return usANSIKeyStrokes[utf16]
    }

    private func postMagnify(at point: CGPoint, phase: Int64, amount: Double) {
        guard let event = CGEvent(source: nil) else { return }
        event.type = CGEventType(rawValue: 29)!
        event.location = point
        event.setIntegerValueField(CGEventField(rawValue: 110)!, value: 8)
        event.setIntegerValueField(CGEventField(rawValue: 132)!, value: phase)
        event.setDoubleValueField(CGEventField(rawValue: 113)!, value: amount)
        postEvent(event)
    }

    private func point(normalizedX x: Double, normalizedY y: Double) -> CGPoint? {
        guard !bounds.isEmpty else { return nil }
        return CGPoint(x: bounds.minX + min(max(x, 0), 1) * (bounds.width - 1),
                       y: bounds.minY + min(max(y, 0), 1) * (bounds.height - 1))
    }

    private static func stepWheelAxis(_ acc: inout Double, delta: Double) -> Int32 {
        guard delta.isFinite, delta != 0 else { return 0 }
        let eps = 1e-5
        if (acc > 0 && delta < 0) || (acc < 0 && delta > 0) {
            acc = 0
        }
        let minVal = Double(Int32.min)
        let maxVal = Double(Int32.max)
        acc = min(max(acc + delta, minVal), maxVal)
        let whole = trunc(acc + (acc >= 0 ? eps : -eps))
        let step = Int32(min(max(whole, minVal), maxVal))
        if step != 0 {
            acc -= Double(step)
            if abs(acc) < eps { acc = 0 }
        }
        return step
    }

    private func flags(fromBits bits: Int, extra: CGEventFlags = []) -> CGEventFlags {
        var flags = extra
        if bits & 1 != 0 { flags.insert(.maskShift) }
        if bits & 2 != 0 { flags.insert(.maskControl) }
        if bits & 4 != 0 { flags.insert(.maskAlternate) }
        if bits & 8 != 0 { flags.insert(.maskCommand) }
        if bits & 16 != 0 { flags.insert(.maskAlphaShift) }
        for key in keysDown {
            if let side = Self.sideModifiers[key], flags.contains(side.generic) {
                flags.insert(side.device)
            }
        }
        return flags
    }

    private func activeModifierFlags() -> CGEventFlags {
        var flags: CGEventFlags = []
        for key in keysDown {
            if let side = Self.sideModifiers[key] {
                flags.insert(side.generic)
                flags.insert(side.device)
            } else if key == Self.fnKeyCode {
                flags.insert(.maskSecondaryFn)
            } else if key == 0x39 {
                flags.insert(.maskAlphaShift)
            }
        }
        return flags
    }
}
