import AppKit
import CTailRTC
import Carbon
import os

struct MousePress {
    private static let counter = OSAllocatedUnfairLock(initialState: Int16(0))
    private var number: Int64 = 0

    mutating func stamp(_ event: CGEvent) {
        switch event.type {
        case .leftMouseDown, .rightMouseDown, .otherMouseDown:
            number = Self.counter.withLock { last in
                last = last == .max ? 1 : last + 1
                return Int64(last)
            }
        case .leftMouseUp, .rightMouseUp, .otherMouseUp:
            event.setIntegerValueField(.mouseEventNumber, value: number)
            number = 0
            return
        case .leftMouseDragged, .rightMouseDragged, .otherMouseDragged:
            break
        default:
            return
        }
        event.setIntegerValueField(.mouseEventNumber, value: number)
    }
}

enum BinaryInputFrame: Equatable {
    case mouseMove(modifiers: UInt8, x: UInt16, y: UInt16, seq: UInt32)
    case mouseButton(down: Bool, modifiers: UInt8, button: UInt8, x: UInt16, y: UInt16, seq: UInt32)
    case wheel(modifiers: UInt8, isPixel: Bool, hasCoords: Bool, x: UInt16, y: UInt16, dx: Float, dy: Float)
    case key(down: Bool, modifiers: UInt8, isRepeat: Bool, code: String)
    case text(String)
    case magnify(phase: UInt8, hasPos: Bool, x: UInt16, y: UInt16, amount: Float)
    case pen(BinaryPenFrame)

    static func decode(_ data: Data) -> BinaryInputFrame? {
        data.withUnsafeBytes { decode($0) }
    }

    static func decode(_ raw: UnsafeRawBufferPointer) -> BinaryInputFrame? {
        guard !raw.isEmpty else { return nil }
        if raw[0] == UInt8(TR_WIRE_OP_PEN) {
            return BinaryPenFrame.decode(raw).map(BinaryInputFrame.pen)
        }
        guard let base = raw.bindMemory(to: UInt8.self).baseAddress else { return nil }
        var parsed = tr_wire_input_t()
        guard tr_wire_parse_input(base, raw.count, &parsed) else { return nil }
        switch Int(parsed.op) {
        case TR_WIRE_OP_MOUSE_MOVE:
            let m = parsed.u.mouse_move
            return .mouseMove(modifiers: m.mods, x: m.x, y: m.y, seq: m.seq)
        case TR_WIRE_OP_MOUSE_DOWN, TR_WIRE_OP_MOUSE_UP:
            let b = parsed.u.mouse_button
            return .mouseButton(down: b.down, modifiers: b.mods, button: b.button, x: b.x, y: b.y, seq: b.seq)
        case TR_WIRE_OP_WHEEL:
            let w = parsed.u.wheel
            return .wheel(
                modifiers: w.mods,
                isPixel: w.is_pixel,
                hasCoords: w.has_coords,
                x: w.x,
                y: w.y,
                dx: w.dx,
                dy: w.dy
            )
        case TR_WIRE_OP_KEY_DOWN, TR_WIRE_OP_KEY_UP:
            let k = parsed.u.key
            guard let ptr = k.code else { return nil }
            let buf = UnsafeBufferPointer(start: ptr, count: Int(k.code_len))
            guard let code = String(bytes: buf, encoding: .utf8) else { return nil }
            return .key(down: k.down, modifiers: k.mods, isRepeat: k.is_repeat, code: code)
        case TR_WIRE_OP_TEXT:
            let t = parsed.u.text
            guard let ptr = t.utf8 else { return nil }
            let buf = UnsafeBufferPointer(start: ptr, count: Int(t.byte_len))
            guard let text = String(bytes: buf, encoding: .utf8) else { return nil }
            return .text(text)
        case TR_WIRE_OP_MAGNIFY:
            let m = parsed.u.magnify
            return .magnify(phase: m.phase, hasPos: m.has_pos, x: m.x, y: m.y, amount: m.amount)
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
    private var inputState: tr_input_state_t = {
        var st = tr_input_state_t()
        tr_input_state_init(&st, UInt16(TR_INPUT_NO_CTRL_KEY))
        return st
    }()
    private var pinchLocation: CGPoint?
    private var forwardedToDaemon = false
    private var lastPointerLocation: CGPoint?
    private var mousePresses = Array(repeating: MousePress(), count: Int(TR_WIRE_MOUSE_BUTTON_COUNT))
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

    private static let stateOps = tr_input_state_ops_t(
        on_key: { ctx, key, down in
            guard let ctx, !down else { return }
            Unmanaged<PlatformInputSession>.fromOpaque(ctx).takeUnretainedValue()
                .emitReleasedKeyOnQueue(CGKeyCode(key))
        },
        on_mouse_button: { ctx, button, down in
            guard let ctx, !down else { return }
            Unmanaged<PlatformInputSession>.fromOpaque(ctx).takeUnretainedValue()
                .emitReleasedMouseButtonOnQueue(button)
        },
        on_pen: nil
    )

    private func withStateOps<R>(_ body: (UnsafePointer<tr_input_state_ops_t>, UnsafeMutableRawPointer) -> R) -> R {
        let ctx = Unmanaged.passUnretained(self).toOpaque()
        return withUnsafePointer(to: Self.stateOps) { opsPtr in
            body(opsPtr, ctx)
        }
    }

    private func emitReleasedKeyOnQueue(_ key: CGKeyCode) {
        let event = CGEvent(keyboardEventSource: nil, virtualKey: key, keyDown: false)
        if Self.modifierKeys.contains(key) { event?.type = .flagsChanged }
        event?.flags = []
        if let event { postEvent(event) }
    }

    private func emitReleasedMouseButtonOnQueue(_ buttonCode: UInt8) {
        guard let buttonNumber = Self.cgButtonNumber(for: Int(buttonCode)) else { return }
        let point = (display == kCGNullDirectDisplay)
            ? (lastPointerLocation ?? CGEvent(source: nil)?.location ?? bounds.origin)
            : (CGEvent(source: nil)?.location ?? lastPointerLocation ?? bounds.origin)
        let up: CGEventType = buttonNumber == 0 ? .leftMouseUp : buttonNumber == 1 ? .rightMouseUp : .otherMouseUp
        if let event = makeMouseEvent(type: up, point: point, cgButtonNumber: buttonNumber) {
            event.flags = []
            postEvent(event)
        }
    }

    private func syncPinchReleaseOnQueue() {
        if !inputState.magnify_active, let loc = pinchLocation {
            pinchLocation = nil
            postMagnify(at: loc, phase: 4, amount: 0)
        }
    }

    init(display: CGDirectDisplayID) {
        self.display = display
        bounds = CGDisplayBounds(display)
        stylus = PlatformStylusState(queue: Self.queue)
        postEvent = { event in
            // [CraniBox] Record remote pointer activity so HostCursorTracker never shows double cursors.
            switch event.type {
            case .mouseMoved, .leftMouseDragged, .rightMouseDragged, .otherMouseDragged,
                 .leftMouseDown, .leftMouseUp, .rightMouseDown, .rightMouseUp,
                 .otherMouseDown, .otherMouseUp:
                HostCursorTracker.noteRemotePointerInput(at: event.location)
            default:
                break
            }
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

    private func releaseLocalInputOnQueue() {
        withStateOps { ops, ctx in
            tr_input_state_release_all(&inputState, ops, ctx)
        }
        syncPinchReleaseOnQueue()
        wheelAccX = 0
        wheelAccY = 0
        lastWheelIsPixel = nil
    }

    private func releaseHeldOnQueue() {
        releaseLocalInputOnQueue()
        stylus.release(fallbackLocation: CGEvent(source: nil)?.location ?? lastPointerLocation, postEvent: postEvent)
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
                   guard !self.forwardedToDaemon else { return }
                   self.stylus.leaveProximity(
                       fallbackLocation: self.lastPointerLocation,
                       modifierFlags: self.activeModifierFlags(),
                       postEvent: self.postEvent
                   )
                   self.releaseLocalInputOnQueue()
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
            guard tr_input_state_mouse_move(&inputState, seq, nil, nil) else { return }
            guard !stylus.isInContact else { return }
            let nx = tr_wire_u16_to_norm(xRaw)
            let ny = tr_wire_u16_to_norm(yRaw)
            guard let point = point(normalizedX: nx, normalizedY: ny) else { return }
            stylus.leaveProximity(
                fallbackLocation: point,
                modifierFlags: activeModifierFlags(),
                postEvent: postEvent
            )
            let previousLocation = lastPointerLocation
            let buttonNumber: Int64
            let type: CGEventType
            let held = inputState.buttons
            if (held & (1 << 0)) != 0 { (buttonNumber, type) = (0, .leftMouseDragged) }
            else if (held & (1 << 2)) != 0 { (buttonNumber, type) = (1, .rightMouseDragged) }
            else if (held & (1 << 1)) != 0 { (buttonNumber, type) = (2, .otherMouseDragged) }
            else if (held & (1 << 3)) != 0 { (buttonNumber, type) = (3, .otherMouseDragged) }
            else if (held & (1 << 4)) != 0 { (buttonNumber, type) = (4, .otherMouseDragged) }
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
            guard let event = makeMouseEvent(
                type: type,
                point: eventPoint,
                cgButtonNumber: buttonNumber,
                deltaX: deltaX,
                deltaY: deltaY
            ) else { return }
            event.flags = flags(fromBits: Int(mods))
            postEvent(event)

        case .mouseButton(let down, let mods, let buttonCode, let xRaw, let yRaw, let seq):
            guard tr_input_state_begin_mouse_button(&inputState, buttonCode, seq, nil, nil),
                  let buttonNumber = Self.cgButtonNumber(for: Int(buttonCode)) else { return }
            let nx = tr_wire_u16_to_norm(xRaw)
            let ny = tr_wire_u16_to_norm(yRaw)
            guard let point = point(normalizedX: nx, normalizedY: ny) else { return }
            lastPointerLocation = point
            guard tr_input_state_commit_mouse_button(&inputState, buttonCode, down, nil, nil) else { return }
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
            }
            guard let event = makeMouseEvent(type: type, point: point, cgButtonNumber: buttonNumber) else { return }
            event.setIntegerValueField(.mouseEventClickState, value: lastClickCount)
            event.flags = flags(fromBits: Int(mods))
            postEvent(event)
            if !down, buttonNumber == 0, let completion = onTextFocus {
                textFocus.request(bounds: bounds, completion: completion)
            }

        case .wheel(let mods, let isPixel, let hasCoords, let xRaw, let yRaw, let dx, let dy):
            let location: CGPoint?
            if hasCoords {
                let nx = tr_wire_u16_to_norm(xRaw)
                let ny = tr_wire_u16_to_norm(yRaw)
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
            let location: CGPoint?
            if hasPos {
                let nx = tr_wire_u16_to_norm(xRaw)
                let ny = tr_wire_u16_to_norm(yRaw)
                location = point(normalizedX: nx, normalizedY: ny)
            } else {
                location = pinchLocation ?? lastPointerLocation ?? CGEvent(source: nil)?.location
            }
            switch Int(phase) {
            case TR_WIRE_MAGNIFY_BEGIN:
                guard let location else { return }
                guard tr_input_state_magnify(&inputState, phase, nil, nil) else { return }
                stylus.leaveProximity(
                    fallbackLocation: location,
                    modifierFlags: activeModifierFlags(),
                    postEvent: postEvent
                )
                pinchLocation = location
                postMagnify(at: location, phase: 1, amount: 0)
            case TR_WIRE_MAGNIFY_CHANGE where pinchLocation != nil && inputState.magnify_active:
                guard let location else { return }
                guard tr_input_state_magnify(&inputState, phase, nil, nil) else { return }
                stylus.leaveProximity(
                    fallbackLocation: location,
                    modifierFlags: activeModifierFlags(),
                    postEvent: postEvent
                )
                pinchLocation = location
                postMagnify(at: location, phase: 2, amount: Double(amount))
            case TR_WIRE_MAGNIFY_END:
                _ = tr_input_state_magnify(&inputState, phase, nil, nil)
                if let endLoc = location ?? pinchLocation, pinchLocation != nil {
                    stylus.leaveProximity(
                        fallbackLocation: endLoc,
                        modifierFlags: activeModifierFlags(),
                        postEvent: postEvent
                    )
                    pinchLocation = nil
                    postMagnify(at: endLoc, phase: 4, amount: 0)
                } else {
                    syncPinchReleaseOnQueue()
                }
            default:
                return
            }

        case .pen(let pen):
            let nx = tr_wire_u16_to_norm(pen.x)
            let ny = tr_wire_u16_to_norm(pen.y)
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

    private func makeMouseEvent(
        type: CGEventType,
        point: CGPoint,
        cgButtonNumber: Int64,
        deltaX: Int64 = 0,
        deltaY: Int64 = 0
    ) -> CGEvent? {
        let button: CGMouseButton = cgButtonNumber == 0 ? .left : cgButtonNumber == 1 ? .right : .center
        guard let event = CGEvent(mouseEventSource: nil, mouseType: type, mouseCursorPosition: point, mouseButton: button) else { return nil }
        if type != .mouseMoved { mousePresses[Int(cgButtonNumber)].stamp(event) }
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
              key <= CGKeyCode(UInt8.max),
              tr_input_state_key(&inputState, UInt8(key), down, nil, nil),
              let event = CGEvent(keyboardEventSource: nil, virtualKey: key, keyDown: down) else { return }
        if Self.modifierKeys.contains(key) { event.type = .flagsChanged }
        let extra: CGEventFlags = down ? (Self.sideModifiers[key]?.generic ?? []) : []
        var eventFlags = flags(fromBits: modifiers, extra: extra)
        if let classification = Self.keyClassificationFlags[key] {
            eventFlags.formUnion(classification)
        }
        if tr_input_state_key_held(&inputState, UInt8(Self.fnKeyCode)) {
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
        guard !bounds.isEmpty,
              bounds.minX.isFinite, bounds.minY.isFinite,
              bounds.width.isFinite, bounds.height.isFinite else { return nil }
        let cx = tr_wire_clamp_norm(x)
        let cy = tr_wire_clamp_norm(y)
        return CGPoint(x: bounds.minX + cx * max(0, bounds.width - 1),
                       y: bounds.minY + cy * max(0, bounds.height - 1))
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
        for (key, side) in Self.sideModifiers where key <= CGKeyCode(UInt8.max) {
            if tr_input_state_key_held(&inputState, UInt8(key)), flags.contains(side.generic) {
                flags.insert(side.device)
            }
        }
        return flags
    }

    private func activeModifierFlags() -> CGEventFlags {
        var flags: CGEventFlags = []
        for (key, side) in Self.sideModifiers where key <= CGKeyCode(UInt8.max) {
            if tr_input_state_key_held(&inputState, UInt8(key)) {
                flags.insert(side.generic)
                flags.insert(side.device)
            }
        }
        if tr_input_state_key_held(&inputState, UInt8(Self.fnKeyCode)) {
            flags.insert(.maskSecondaryFn)
        }
        if tr_input_state_key_held(&inputState, 0x39) {
            flags.insert(.maskAlphaShift)
        }
        return flags
    }
}
