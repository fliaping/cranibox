import ApplicationServices
import Foundation

final class TextFocusProbe: @unchecked Sendable {
    private let queue = DispatchQueue(label: "com.reddawn.tailremote.text-focus", qos: .utility)
    private let lock = NSLock()
    private var generation: UInt64 = 0

    func cancel() {
        lock.lock()
        generation &+= 1
        lock.unlock()
    }

    func request(bounds: CGRect, completion: @escaping @Sendable (Data) -> Void) {
        lock.lock()
        generation &+= 1
        let ticket = generation
        lock.unlock()
        queue.asyncAfter(deadline: .now() + .milliseconds(40)) { [weak self] in
            guard let self, self.current(ticket) else { return }
            let frame = Self.read(bounds: bounds)
            guard self.current(ticket) else { return }
            completion(frame)
        }
    }

    private func current(_ ticket: UInt64) -> Bool {
        lock.lock()
        defer { lock.unlock() }
        return generation == ticket
    }

    static func read(bounds: CGRect) -> Data {
        var frame: [UInt8] = [0x17, 0, 0, 0, 0, 0]
        guard AXIsProcessTrusted() else { return Data(frame) }
        let system = AXUIElementCreateSystemWide()
        AXUIElementSetMessagingTimeout(system, 0.08)
        var focused: CFTypeRef?
        guard AXUIElementCopyAttributeValue(system, kAXFocusedUIElementAttribute as CFString, &focused) == .success,
              let focused, CFGetTypeID(focused) == AXUIElementGetTypeID() else { return Data(frame) }
        let element = unsafeBitCast(focused, to: AXUIElement.self)
        AXUIElementSetMessagingTimeout(element, 0.08)
        func attribute(_ name: String) -> CFTypeRef? {
            var value: CFTypeRef?
            guard AXUIElementCopyAttributeValue(element, name as CFString, &value) == .success else { return nil }
            return value
        }
        let role = attribute(kAXRoleAttribute) as? String ?? ""
        let subrole = attribute(kAXSubroleAttribute) as? String ?? ""
        let secure = role == "AXSecureTextField" || subrole == "AXSecureTextField"
        let editable = attribute("AXEditable") as? Bool
        let textRole = ["AXTextField", "AXTextArea", "AXSearchField", "AXComboBox"].contains(role)
        var valueSettable = DarwinBoolean(false)
        let settableResult = AXUIElementIsAttributeSettable(element, kAXValueAttribute as CFString, &valueSettable)
        let writableRole = textRole && editable != false && (settableResult != .success || valueSettable.boolValue)
        guard secure || editable == true || writableRole else { return Data(frame) }
        frame[1] = secure ? 3 : 1
        if let position = attribute(kAXPositionAttribute), let size = attribute(kAXSizeAttribute),
           CFGetTypeID(position) == AXValueGetTypeID(), CFGetTypeID(size) == AXValueGetTypeID() {
            var point = CGPoint.zero
            var dimensions = CGSize.zero
            if AXValueGetValue(unsafeBitCast(position, to: AXValue.self), .cgPoint, &point),
               AXValueGetValue(unsafeBitCast(size, to: AXValue.self), .cgSize, &dimensions),
               dimensions.width > 0, dimensions.height > 0, bounds.width > 0, bounds.height > 0 {
                let center = CGPoint(x: point.x + dimensions.width / 2, y: point.y + dimensions.height / 2)
                if center.x.isFinite, center.y.isFinite, bounds.contains(center) {
                    let x = UInt16(((center.x - bounds.minX) / bounds.width * 65535).rounded())
                    let y = UInt16(((center.y - bounds.minY) / bounds.height * 65535).rounded())
                    frame[1] |= 4
                    frame[2] = UInt8(truncatingIfNeeded: x)
                    frame[3] = UInt8(x >> 8)
                    frame[4] = UInt8(truncatingIfNeeded: y)
                    frame[5] = UInt8(y >> 8)
                }
            }
        }
        return Data(frame)
    }
}
