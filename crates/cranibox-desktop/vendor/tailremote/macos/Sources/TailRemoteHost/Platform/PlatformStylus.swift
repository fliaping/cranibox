import AppKit
import CoreGraphics
import Foundation

struct BinaryPenFrame: Equatable {
    enum Phase: UInt8, Equatable {
        case hover = 0
        case down = 1
        case move = 2
        case up = 3
    }

    let phase: Phase
    let barrel: Bool
    let eraser: Bool
    let hasHoverTilt: Bool
    let hasRoll: Bool
    let x: UInt16
    let y: UInt16
    let pressure: UInt16
    let tiltX: Int16
    let tiltY: Int16
    let azimuth: UInt16
    let roll: UInt16
    let seq: UInt32

    static func decode(_ raw: UnsafeRawBufferPointer) -> BinaryPenFrame? {
        guard raw.count == 20,
              let base = raw.baseAddress?.assumingMemoryBound(to: UInt8.self),
              base[0] == 0x09,
              let phase = Phase(rawValue: base[1] & 0x03) else {
            return nil
        }
        let flags = base[1]
        let x = UInt16(base[2]) | (UInt16(base[3]) << 8)
        let y = UInt16(base[4]) | (UInt16(base[5]) << 8)
        let pressure = UInt16(base[6]) | (UInt16(base[7]) << 8)
        let tiltX = Int16(bitPattern: UInt16(base[8]) | (UInt16(base[9]) << 8))
        let tiltY = Int16(bitPattern: UInt16(base[10]) | (UInt16(base[11]) << 8))
        let azimuth = UInt16(base[12]) | (UInt16(base[13]) << 8)
        let roll = UInt16(base[14]) | (UInt16(base[15]) << 8)
        let seq = UInt32(base[16])
            | (UInt32(base[17]) << 8)
            | (UInt32(base[18]) << 16)
            | (UInt32(base[19]) << 24)
        return BinaryPenFrame(
            phase: phase,
            barrel: (flags & 0x04) != 0,
            eraser: (flags & 0x08) != 0,
            hasHoverTilt: (flags & 0x10) != 0,
            hasRoll: (flags & 0x20) != 0,
            x: x,
            y: y,
            pressure: pressure,
            tiltX: tiltX,
            tiltY: tiltY,
            azimuth: azimuth,
            roll: roll,
            seq: seq
        )
    }
}

final class PlatformStylusState {
    private static let capabilityMask: Int64 = 0x25C7
    private static let penPointerType: Int64 = 1
    private static let eraserPointerType: Int64 = 3

    private let queue: DispatchQueue
    private let inactivityTimeoutNs: UInt64
    var modifierFlagsProvider: (() -> CGEventFlags)?
    private var inactivityTimer: DispatchSourceTimer?
    private var timerArmed = false
    private var lastActivityNs: UInt64 = 0
    private var inProximity = false
    private var mousePress = MousePress()
    private var inContact = false
    var isInContact: Bool { inContact }
    private var currentEraser = false
    private var lastLocation: CGPoint?
    private var lastSeq: UInt32 = 0
    private var hasSeq = false

    init(queue: DispatchQueue, inactivityTimeoutNs: UInt64 = 1_500_000_000) {
        self.queue = queue
        self.inactivityTimeoutNs = inactivityTimeoutNs
    }

    deinit {
        inactivityTimer?.cancel()
    }

    @discardableResult
    func handle(
        _ frame: BinaryPenFrame,
        point: CGPoint,
        modifierFlags: CGEventFlags,
        postEvent: @escaping (CGEvent) -> Void
    ) -> Bool {
        switch frame.phase {
        case .hover, .move:
            if frame.seq != 0 {
                if hasSeq && Int32(bitPattern: frame.seq &- lastSeq) <= 0 {
                    return false
                }
                lastSeq = frame.seq
                hasSeq = true
            }
        case .down, .up:
            if frame.seq != 0 && (!hasSeq || Int32(bitPattern: frame.seq &- lastSeq) > 0) {
                lastSeq = frame.seq
                hasSeq = true
            }
        }

        let previousLocation = lastLocation
        lastLocation = point
        lastActivityNs = DispatchTime.now().uptimeNanoseconds

        if !inProximity {
            emitProximity(
                entering: true,
                eraser: frame.eraser,
                point: point,
                modifierFlags: modifierFlags,
                postEvent: postEvent
            )
            inProximity = true
            currentEraser = frame.eraser
        } else if frame.eraser != currentEraser {
            if inContact {
                inContact = false
                emitTabletMouse(
                    type: .leftMouseUp,
                    point: previousLocation ?? point,
                    previous: nil,
                    xRaw: frame.x,
                    yRaw: frame.y,
                    pressure: 0,
                    tiltX: 0,
                    tiltY: 0,
                    rotation: 0,
                    buttons: 0,
                    clickState: 0,
                    modifierFlags: modifierFlags,
                    postEvent: postEvent
                )
            }
            emitProximity(
                entering: false,
                eraser: currentEraser,
                point: point,
                modifierFlags: modifierFlags,
                postEvent: postEvent
            )
            emitProximity(
                entering: true,
                eraser: frame.eraser,
                point: point,
                modifierFlags: modifierFlags,
                postEvent: postEvent
            )
            currentEraser = frame.eraser
        }

        let clampedTiltX = Double(min(max(Int(frame.tiltX), -9000), 9000)) / 9000.0
        let clampedTiltY = Double(min(max(Int(frame.tiltY), -9000), 9000)) / 9000.0
        let rotation = frame.hasRoll ? Double(min(Int(frame.roll), 35999)) / 100.0 : 0.0
        let barrelMask: Int64 = frame.barrel ? 0x02 : 0x00

        switch frame.phase {
        case .hover:
            if inContact {
                inContact = false
                emitTabletMouse(
                    type: .leftMouseUp,
                    point: previousLocation ?? point,
                    previous: nil,
                    xRaw: frame.x,
                    yRaw: frame.y,
                    pressure: 0,
                    tiltX: 0,
                    tiltY: 0,
                    rotation: rotation,
                    buttons: barrelMask,
                    clickState: 0,
                    modifierFlags: modifierFlags,
                    postEvent: postEvent
                )
            }
            let tx = frame.hasHoverTilt ? clampedTiltX : 0.0
            let ty = frame.hasHoverTilt ? clampedTiltY : 0.0
            emitTabletMouse(
                type: .mouseMoved,
                point: point,
                previous: previousLocation,
                xRaw: frame.x,
                yRaw: frame.y,
                pressure: 0,
                tiltX: tx,
                tiltY: ty,
                rotation: rotation,
                buttons: barrelMask,
                clickState: 0,
                modifierFlags: modifierFlags,
                postEvent: postEvent
            )
            armInactivityTimerIfNeeded(postEvent: postEvent)

        case .down:
            let mouseType: CGEventType = inContact ? .leftMouseDragged : .leftMouseDown
            let clickState: Int64 = inContact ? 0 : 1
            inContact = true
            let pressure = min(max(Double(frame.pressure) / 65535.0, 0.0), 1.0)
            emitTabletMouse(
                type: mouseType,
                point: point,
                previous: previousLocation,
                xRaw: frame.x,
                yRaw: frame.y,
                pressure: pressure,
                tiltX: clampedTiltX,
                tiltY: clampedTiltY,
                rotation: rotation,
                buttons: 0x01 | barrelMask,
                clickState: clickState,
                modifierFlags: modifierFlags,
                postEvent: postEvent
            )

        case .move:
            if inContact {
                let pressure = min(max(Double(frame.pressure) / 65535.0, 0.0), 1.0)
                emitTabletMouse(
                    type: .leftMouseDragged,
                    point: point,
                    previous: previousLocation,
                    xRaw: frame.x,
                    yRaw: frame.y,
                    pressure: pressure,
                    tiltX: clampedTiltX,
                    tiltY: clampedTiltY,
                    rotation: rotation,
                    buttons: 0x01 | barrelMask,
                    clickState: 0,
                    modifierFlags: modifierFlags,
                    postEvent: postEvent
                )
            } else {
                let tx = frame.hasHoverTilt ? clampedTiltX : 0.0
                let ty = frame.hasHoverTilt ? clampedTiltY : 0.0
                emitTabletMouse(
                    type: .mouseMoved,
                    point: point,
                    previous: previousLocation,
                    xRaw: frame.x,
                    yRaw: frame.y,
                    pressure: 0,
                    tiltX: tx,
                    tiltY: ty,
                    rotation: rotation,
                    buttons: barrelMask,
                    clickState: 0,
                    modifierFlags: modifierFlags,
                    postEvent: postEvent
                )
                armInactivityTimerIfNeeded(postEvent: postEvent)
            }

        case .up:
            if inContact {
                inContact = false
                emitTabletMouse(
                    type: .leftMouseUp,
                    point: point,
                    previous: previousLocation,
                    xRaw: frame.x,
                    yRaw: frame.y,
                    pressure: 0,
                    tiltX: clampedTiltX,
                    tiltY: clampedTiltY,
                    rotation: rotation,
                    buttons: barrelMask,
                    clickState: 1,
                    modifierFlags: modifierFlags,
                    postEvent: postEvent
                )
            }
            armInactivityTimerIfNeeded(postEvent: postEvent)
        }
        return true
    }

    func leaveProximity(
        fallbackLocation: CGPoint?,
        modifierFlags: CGEventFlags,
        postEvent: (CGEvent) -> Void
    ) {
        guard inProximity || inContact else { return }
        if timerArmed, let timer = inactivityTimer {
            timer.schedule(deadline: .distantFuture)
            timerArmed = false
        }
        let point = lastLocation ?? fallbackLocation ?? .zero
        if inContact {
            inContact = false
            emitTabletMouse(
                type: .leftMouseUp,
                point: point,
                previous: nil,
                xRaw: 0,
                yRaw: 0,
                pressure: 0,
                tiltX: 0,
                tiltY: 0,
                rotation: 0,
                buttons: 0,
                clickState: 0,
                modifierFlags: modifierFlags,
                postEvent: postEvent
            )
        }
        if inProximity {
            inProximity = false
            emitProximity(
                entering: false,
                eraser: currentEraser,
                point: point,
                modifierFlags: modifierFlags,
                postEvent: postEvent
            )
        }
    }

    func release(
        fallbackLocation: CGPoint?,
        modifierFlags: CGEventFlags = [],
        postEvent: (CGEvent) -> Void
    ) {
        leaveProximity(
            fallbackLocation: fallbackLocation,
            modifierFlags: modifierFlags,
            postEvent: postEvent
        )
        disarmInactivityTimer()
        lastLocation = nil
        hasSeq = false
        lastSeq = 0
    }

    private func armInactivityTimerIfNeeded(postEvent: @escaping (CGEvent) -> Void) {
        guard inProximity, !inContact, inactivityTimeoutNs > 0 else { return }
        if inactivityTimer == nil {
            let timer = DispatchSource.makeTimerSource(queue: queue)
            timer.setEventHandler { [weak self] in
                self?.checkInactivity(postEvent: postEvent)
            }
            inactivityTimer = timer
            timer.schedule(
                deadline: .now() + .nanoseconds(Int(inactivityTimeoutNs)),
                leeway: .milliseconds(25)
            )
            timerArmed = true
            timer.resume()
            return
        }
        if !timerArmed, let timer = inactivityTimer {
            timer.schedule(
                deadline: .now() + .nanoseconds(Int(inactivityTimeoutNs)),
                leeway: .milliseconds(25)
            )
            timerArmed = true
        }
    }

    private func disarmInactivityTimer() {
        if let timer = inactivityTimer {
            timer.cancel()
            inactivityTimer = nil
            timerArmed = false
        }
    }

    private func checkInactivity(postEvent: @escaping (CGEvent) -> Void) {
        timerArmed = false
        guard inProximity, !inContact else { return }
        let nowNs = DispatchTime.now().uptimeNanoseconds
        let elapsed = nowNs >= lastActivityNs ? (nowNs - lastActivityNs) : 0
        if elapsed >= inactivityTimeoutNs {
            inProximity = false
            emitProximity(
                entering: false,
                eraser: currentEraser,
                point: lastLocation ?? .zero,
                modifierFlags: modifierFlagsProvider?() ?? [],
                postEvent: postEvent
            )
            if let timer = inactivityTimer {
                timer.schedule(deadline: .distantFuture)
            }
        } else if let timer = inactivityTimer {
            let remaining = inactivityTimeoutNs - elapsed
            timer.schedule(deadline: .now() + .nanoseconds(Int(remaining)), leeway: .milliseconds(25))
            timerArmed = true
        }
    }

    private func emitProximity(
        entering: Bool,
        eraser: Bool,
        point: CGPoint,
        modifierFlags: CGEventFlags,
        postEvent: (CGEvent) -> Void
    ) {
        guard let event = CGEvent(source: nil) else { return }
        event.type = .tabletProximity
        event.location = point
        event.flags = modifierFlags
        event.setIntegerValueField(.tabletProximityEventEnterProximity, value: entering ? 1 : 0)
        event.setIntegerValueField(
            .tabletProximityEventPointerType,
            value: eraser ? Self.eraserPointerType : Self.penPointerType
        )
        event.setIntegerValueField(.tabletProximityEventDeviceID, value: 1)
        event.setIntegerValueField(.tabletProximityEventSystemTabletID, value: 1)
        event.setIntegerValueField(.tabletProximityEventPointerID, value: 1)
        event.setIntegerValueField(.tabletProximityEventVendorID, value: 1)
        event.setIntegerValueField(.tabletProximityEventTabletID, value: 1)
        event.setIntegerValueField(.tabletProximityEventCapabilityMask, value: Self.capabilityMask)
        postEvent(event)
    }

    private func emitTabletMouse(
        type: CGEventType,
        point: CGPoint,
        previous: CGPoint?,
        xRaw: UInt16,
        yRaw: UInt16,
        pressure: Double,
        tiltX: Double,
        tiltY: Double,
        rotation: Double,
        buttons: Int64,
        clickState: Int64,
        modifierFlags: CGEventFlags,
        postEvent: (CGEvent) -> Void
    ) {
        guard let event = CGEvent(
            mouseEventSource: nil,
            mouseType: type,
            mouseCursorPosition: point,
            mouseButton: .left
        ) else { return }
        mousePress.stamp(event)
        event.flags = modifierFlags
        if let previous {
            let dx = Int64((point.x - previous.x).rounded())
            let dy = Int64((point.y - previous.y).rounded())
            if dx != 0 { event.setIntegerValueField(.mouseEventDeltaX, value: dx) }
            if dy != 0 { event.setIntegerValueField(.mouseEventDeltaY, value: dy) }
        }
        if clickState > 0 {
            event.setIntegerValueField(.mouseEventClickState, value: clickState)
        }
        event.setIntegerValueField(.mouseEventSubtype, value: Int64(CGEventMouseSubtype.tabletPoint.rawValue))
        event.setDoubleValueField(.mouseEventPressure, value: pressure)
        event.setDoubleValueField(.tabletEventPointPressure, value: pressure)
        event.setDoubleValueField(.tabletEventTiltX, value: tiltX)
        event.setDoubleValueField(.tabletEventTiltY, value: tiltY)
        event.setDoubleValueField(.tabletEventRotation, value: rotation)
        event.setIntegerValueField(.tabletEventPointButtons, value: buttons)
        event.setIntegerValueField(.tabletEventPointX, value: Int64(xRaw))
        event.setIntegerValueField(.tabletEventPointY, value: Int64(yRaw))
        event.setIntegerValueField(.tabletEventDeviceID, value: 1)
        postEvent(event)
    }
}
