import AppKit
import Carbon

extension PlatformInputSession {
    struct SideModifier {
        let generic: CGEventFlags
        let device: CGEventFlags
    }

    private struct InputSourceInfo: Equatable, Sendable {
        let id: String
        let isASCIICapable: Bool
        let isKorean: Bool
    }

    struct InputSourceShortcut: Equatable, Sendable {
        let keyCode: CGKeyCode
        let flags: CGEventFlags
    }

    private enum HangulTogglePlan: Equatable, Sendable {
        case none
        case postShortcut(InputSourceShortcut, fallbackSourceID: String)
        case selectSource(String)
    }

    private static let layoutCacheLock = NSLock()
    private static var layoutObserverInstalled = false
    private static var cachedLayoutSourceKey: String?
    private static var cachedLayoutASCIIMap: [UInt16: TextKeyStroke] = [:]
    private static var cachedInputSources: [InputSourceInfo] = []
    private static var cachedCurrentInputSourceID: String?
    private static var lastKoreanInputSourceID: String?
    private static var lastASCIIInputSourceID: String?
    private static var hangulFallbackGen: UInt64 = 0
    private static var pendingHangulTargetID: String?

    static func primeKeyboardLayoutSnapshot() {
        if Thread.isMainThread {
            _ = refreshKeyboardLayoutASCIIMapOnMain(reloadEnabledSources: true)
        } else {
            DispatchQueue.main.async {
                _ = refreshKeyboardLayoutASCIIMapOnMain(reloadEnabledSources: true)
            }
        }
    }

    private static func inputSourceID(_ source: TISInputSource) -> String {
        guard let raw = TISGetInputSourceProperty(source, kTISPropertyInputSourceID) else { return "" }
        return Unmanaged<CFString>.fromOpaque(raw).takeUnretainedValue() as String
    }

    private static func inputSourceBool(_ source: TISInputSource, _ key: CFString) -> Bool {
        guard let raw = TISGetInputSourceProperty(source, key) else { return false }
        return CFBooleanGetValue(Unmanaged<CFBoolean>.fromOpaque(raw).takeUnretainedValue())
    }

    private static func inputSourceLanguages(_ source: TISInputSource) -> [String] {
        guard let raw = TISGetInputSourceProperty(source, kTISPropertyInputSourceLanguages) else { return [] }
        return Unmanaged<CFArray>.fromOpaque(raw).takeUnretainedValue() as? [String] ?? []
    }

    private static func isKoreanInputSource(id: String, languages: [String]) -> Bool {
        if languages.contains(where: { $0 == "ko" || $0.hasPrefix("ko-") || $0.hasPrefix("ko_") }) {
            return true
        }
        let lower = id.lowercased()
        return lower.contains("korean") || lower.contains("hangul") || lower.contains("gureum")
    }

    private static func querySelectableKeyboardInputSourcesOnMain() -> [InputSourceInfo] {
        let filter: [CFString: Any] = [
            kTISPropertyInputSourceCategory: kTISCategoryKeyboardInputSource as Any,
            kTISPropertyInputSourceIsSelectCapable: kCFBooleanTrue as Any,
            kTISPropertyInputSourceIsEnabled: kCFBooleanTrue as Any,
        ]
        guard let list = TISCreateInputSourceList(filter as CFDictionary, false)?.takeRetainedValue() as? [TISInputSource] else {
            return []
        }
        return list.compactMap { src in
            let id = inputSourceID(src)
            guard !id.isEmpty else { return nil }
            return InputSourceInfo(
                id: id,
                isASCIICapable: inputSourceBool(src, kTISPropertyInputSourceIsASCIICapable),
                isKorean: isKoreanInputSource(id: id, languages: inputSourceLanguages(src))
            )
        }
    }

    private static func selectInputSourceOnMain(id targetID: String) {
        let filter: [CFString: Any] = [
            kTISPropertyInputSourceID: targetID as CFString,
            kTISPropertyInputSourceCategory: kTISCategoryKeyboardInputSource as Any,
            kTISPropertyInputSourceIsSelectCapable: kCFBooleanTrue as Any,
            kTISPropertyInputSourceIsEnabled: kCFBooleanTrue as Any,
        ]
        guard let list = TISCreateInputSourceList(filter as CFDictionary, false)?.takeRetainedValue() as? [TISInputSource],
              let source = list.first else { return }
        _ = TISSelectInputSource(source)
    }

    static func parseInputSourceShortcut(from hotKeys: [String: Any]?) -> InputSourceShortcut? {
        let allowedFlags: CGEventFlags = [.maskShift, .maskControl, .maskAlternate, .maskCommand, .maskSecondaryFn]
        func parseEntry(_ key: String, defaultFlags: CGEventFlags) -> (present: Bool, shortcut: InputSourceShortcut?) {
            guard let entry = hotKeys?[key] as? [String: Any] else { return (false, nil) }
            let enabled = (entry["enabled"] as? NSNumber)?.boolValue ?? true
            guard enabled else { return (true, nil) }
            if let value = entry["value"] as? [String: Any],
               let params = value["parameters"] as? [Any],
               params.count >= 3,
               let rawKey = (params[1] as? NSNumber)?.intValue,
               let rawMods = (params[2] as? NSNumber)?.uint64Value {
                guard rawKey >= 0, rawKey <= 127 else { return (true, nil) }
                let flags = CGEventFlags(rawValue: rawMods).intersection(allowedFlags)
                return (true, InputSourceShortcut(keyCode: CGKeyCode(rawKey), flags: flags))
            }
            return (true, InputSourceShortcut(keyCode: 0x31, flags: defaultFlags))
        }

        let entry60 = parseEntry("60", defaultFlags: .maskControl)
        if !entry60.present {
            return InputSourceShortcut(keyCode: 0x31, flags: .maskControl)
        }
        if let shortcut60 = entry60.shortcut {
            return shortcut60
        }
        let entry61 = parseEntry("61", defaultFlags: [.maskControl, .maskAlternate])
        return entry61.shortcut
    }

    private static func resolveHangulTogglePlan(
        sources: [InputSourceInfo],
        currentSourceID: String,
        preferredKoreanSourceID: String?,
        preferredASCIISourceID: String?,
        shortcut: InputSourceShortcut?
    ) -> HangulTogglePlan {
        let koreanSources = sources.filter(\.isKorean)
        guard !koreanSources.isEmpty else { return .none }

        let currentIsKorean = sources.first(where: { $0.id == currentSourceID })?.isKorean
            ?? isKoreanInputSource(id: currentSourceID, languages: [])
        let targetID: String
        if currentIsKorean {
            if let preferredASCIISourceID,
               let match = sources.first(where: { $0.id == preferredASCIISourceID && !$0.isKorean }) {
                targetID = match.id
            } else if let ascii = sources.first(where: { $0.isASCIICapable && !$0.isKorean }) {
                targetID = ascii.id
            } else if let fallback = sources.first(where: { !$0.isKorean }) {
                targetID = fallback.id
            } else {
                return .none
            }
        } else {
            if let preferredKoreanSourceID,
               let match = koreanSources.first(where: { $0.id == preferredKoreanSourceID }) {
                targetID = match.id
            } else {
                targetID = koreanSources[0].id
            }
        }
        guard !targetID.isEmpty, targetID != currentSourceID else { return .none }
        if sources.count == 2, let shortcut {
            return .postShortcut(shortcut, fallbackSourceID: targetID)
        }
        return .selectSource(targetID)
    }

    static func shortcutEventFlags(for shortcut: InputSourceShortcut) -> CGEventFlags {
        var flags = shortcut.flags
        if flags.contains(.maskControl) { flags.insert(CGEventFlags(rawValue: 0x00000001)) }
        if flags.contains(.maskShift) { flags.insert(CGEventFlags(rawValue: 0x00000002)) }
        if flags.contains(.maskAlternate) { flags.insert(CGEventFlags(rawValue: 0x00000020)) }
        if flags.contains(.maskCommand) { flags.insert(CGEventFlags(rawValue: 0x00000008)) }
        if let classification = keyClassificationFlags[shortcut.keyCode] {
            flags.formUnion(classification)
        }
        return flags
    }

    func toggleKoreanInputSource() {
        guard !stopped else { return }
        let hasSnapshot = Self.layoutCacheLock.withLock { Self.cachedCurrentInputSourceID != nil }
        if !hasSnapshot {
            if Thread.isMainThread {
                _ = Self.refreshKeyboardLayoutASCIIMapOnMain(reloadEnabledSources: true)
            } else {
                DispatchQueue.main.async { [weak self] in
                    _ = Self.refreshKeyboardLayoutASCIIMapOnMain(reloadEnabledSources: true)
                    guard let self, !self.stopped else { return }
                    Self.enqueue {
                        guard !self.stopped else { return }
                        self.executeHangulToggleFromCache()
                    }
                }
                return
            }
        }
        executeHangulToggleFromCache()
    }

    private func executeHangulToggleFromCache() {
        guard !stopped else { return }
        let hotKeys = UserDefaults(suiteName: "com.apple.symbolichotkeys")?.dictionary(forKey: "AppleSymbolicHotKeys")
        let shortcut = Self.parseInputSourceShortcut(from: hotKeys)
        let (gen, plan): (UInt64, HangulTogglePlan) = Self.layoutCacheLock.withLock {
            let resolved = Self.resolveHangulTogglePlan(
                sources: Self.cachedInputSources,
                currentSourceID: Self.cachedCurrentInputSourceID ?? "",
                preferredKoreanSourceID: Self.lastKoreanInputSourceID,
                preferredASCIISourceID: Self.lastASCIIInputSourceID,
                shortcut: shortcut
            )
            let targetID: String?
            switch resolved {
            case .none:
                targetID = nil
            case .selectSource(let id):
                targetID = id
            case .postShortcut(_, let fallbackID):
                targetID = fallbackID
            }
            if let targetID {
                Self.hangulFallbackGen &+= 1
                Self.pendingHangulTargetID = targetID
                Self.cachedCurrentInputSourceID = targetID
                if let info = Self.cachedInputSources.first(where: { $0.id == targetID }) {
                    if info.isKorean {
                        Self.lastKoreanInputSourceID = targetID
                    } else if info.isASCIICapable {
                        Self.lastASCIIInputSourceID = targetID
                    }
                }
            }
            return (Self.hangulFallbackGen, resolved)
        }
        switch plan {
        case .none:
            return
        case .selectSource(let targetID):
            DispatchQueue.main.async { [weak self] in
                let isCurrentGen = Self.layoutCacheLock.withLock { Self.hangulFallbackGen == gen }
                guard isCurrentGen else { return }
                guard let self, !self.stopped else {
                    Self.layoutCacheLock.withLock {
                        if Self.hangulFallbackGen == gen {
                            Self.pendingHangulTargetID = nil
                        }
                    }
                    _ = Self.refreshKeyboardLayoutASCIIMapOnMain()
                    return
                }
                Self.selectInputSourceOnMain(id: targetID)
                DispatchQueue.main.asyncAfter(deadline: .now() + .milliseconds(60)) {
                    let stillPending: Bool = Self.layoutCacheLock.withLock {
                        guard Self.hangulFallbackGen == gen else { return false }
                        Self.pendingHangulTargetID = nil
                        return true
                    }
                    guard stillPending else { return }
                    _ = Self.refreshKeyboardLayoutASCIIMapOnMain()
                }
            }
        case .postShortcut(let shortcut, let fallbackID):
            let eventFlags = Self.shortcutEventFlags(for: shortcut)
            if let downEvent = CGEvent(keyboardEventSource: nil, virtualKey: shortcut.keyCode, keyDown: true),
               let upEvent = CGEvent(keyboardEventSource: nil, virtualKey: shortcut.keyCode, keyDown: false) {
                downEvent.flags = eventFlags
                upEvent.flags = eventFlags
                postEvent(downEvent)
                postEvent(upEvent)
            }
            DispatchQueue.main.asyncAfter(deadline: .now() + .milliseconds(60)) { [weak self] in
                let stillPending: Bool = Self.layoutCacheLock.withLock {
                    guard Self.hangulFallbackGen == gen else { return false }
                    Self.pendingHangulTargetID = nil
                    return true
                }
                guard stillPending else { return }
                if let self, !self.stopped {
                    let nowID = (TISCopyCurrentKeyboardInputSource()?.takeRetainedValue()).map(Self.inputSourceID) ?? ""
                    if nowID != fallbackID {
                        Self.selectInputSourceOnMain(id: fallbackID)
                    }
                }
                _ = Self.refreshKeyboardLayoutASCIIMapOnMain()
            }
        }
    }

    private static func mergeLayoutASCIIMap(from source: TISInputSource, into map: inout [UInt16: TextKeyStroke]) {
        guard let raw = TISGetInputSourceProperty(source, kTISPropertyUnicodeKeyLayoutData) else { return }
        let data = Unmanaged<CFData>.fromOpaque(raw).takeUnretainedValue()
        guard let bytes = CFDataGetBytePtr(data) else { return }
        let layoutPtr = bytes.withMemoryRebound(to: UCKeyboardLayout.self, capacity: 1) { $0 }
        let kbdType = UInt32(LMGetKbdType())
        let modifierLevels: [(UInt32, CGEventFlags)] = [
            (0, []),
            (UInt32(shiftKey >> 8) & 0xFF, .maskShift),
            (UInt32(optionKey >> 8) & 0xFF, .maskAlternate),
            (UInt32((shiftKey | optionKey) >> 8) & 0xFF, [.maskShift, .maskAlternate]),
        ]
        for (modState, flags) in modifierLevels {
            for keyCode in textLookupKeyCodes {
                var deadKeyState: UInt32 = 0
                var chars = [UniChar](repeating: 0, count: 4)
                var actualLen = 0
                let status = UCKeyTranslate(
                    layoutPtr,
                    keyCode,
                    UInt16(kUCKeyActionDown),
                    modState,
                    kbdType,
                    OptionBits(kUCKeyTranslateNoDeadKeysBit),
                    &deadKeyState,
                    chars.count,
                    &actualLen,
                    &chars
                )
                if status == noErr, deadKeyState == 0, actualLen == 1,
                   chars[0] >= 0x20, chars[0] <= 0x7E, map[chars[0]] == nil {
                    map[chars[0]] = TextKeyStroke(keyCode: keyCode, flags: flags)
                }
            }
        }
    }

    static func currentKeyboardLayoutASCIIMap() -> [UInt16: TextKeyStroke] {
        if Thread.isMainThread {
            return refreshKeyboardLayoutASCIIMapOnMain()
        }
        let cached: [UInt16: TextKeyStroke]? = layoutCacheLock.withLock {
            cachedLayoutSourceKey != nil ? cachedLayoutASCIIMap : nil
        }
        if let cached {
            return cached
        }
        DispatchQueue.main.async {
            _ = refreshKeyboardLayoutASCIIMapOnMain(reloadEnabledSources: true)
        }
        return usANSIKeyStrokes
    }

    private static func refreshKeyboardLayoutASCIIMapOnMain(reloadEnabledSources: Bool = false) -> [UInt16: TextKeyStroke] {
        if !layoutObserverInstalled {
            layoutObserverInstalled = true
            DistributedNotificationCenter.default().addObserver(
                forName: Notification.Name(kTISNotifySelectedKeyboardInputSourceChanged as String),
                object: nil,
                queue: .main
            ) { _ in
                _ = refreshKeyboardLayoutASCIIMapOnMain()
            }
            DistributedNotificationCenter.default().addObserver(
                forName: Notification.Name(kTISNotifyEnabledKeyboardInputSourcesChanged as String),
                object: nil,
                queue: .main
            ) { _ in
                _ = refreshKeyboardLayoutASCIIMapOnMain(reloadEnabledSources: true)
            }
        }
        let activeInput = TISCopyCurrentKeyboardInputSource()?.takeRetainedValue()
        let activeID = activeInput.map(inputSourceID) ?? ""
        let ascii = TISCopyCurrentASCIICapableKeyboardLayoutInputSource()?.takeRetainedValue()
        let asciiID = ascii.map(inputSourceID) ?? ""
        let needSources = layoutCacheLock.withLock {
            reloadEnabledSources || cachedInputSources.isEmpty || (!activeID.isEmpty && !cachedInputSources.contains(where: { $0.id == activeID }))
        }
        let freshSources = needSources ? querySelectableKeyboardInputSourcesOnMain() : nil
        layoutCacheLock.withLock {
            if let freshSources {
                cachedInputSources = freshSources
            }
            if let pending = pendingHangulTargetID {
                if activeID == pending {
                    pendingHangulTargetID = nil
                    hangulFallbackGen &+= 1
                    cachedCurrentInputSourceID = activeID
                }
            } else {
                cachedCurrentInputSourceID = activeID
            }
            if pendingHangulTargetID == nil {
                if let info = cachedInputSources.first(where: { $0.id == activeID }) {
                    if info.isKorean {
                        lastKoreanInputSourceID = activeID
                    } else if info.isASCIICapable {
                        lastASCIIInputSourceID = activeID
                    }
                } else if !asciiID.isEmpty, lastASCIIInputSourceID == nil {
                    lastASCIIInputSourceID = asciiID
                }
            }
        }

        let current = TISCopyCurrentKeyboardLayoutInputSource()?.takeRetainedValue()
        let cacheKey = "\(current.map(inputSourceID) ?? "")|\(asciiID)"
        if let existing: [UInt16: TextKeyStroke] = layoutCacheLock.withLock({
            cachedLayoutSourceKey == cacheKey ? cachedLayoutASCIIMap : nil
        }) {
            return existing
        }
        var map: [UInt16: TextKeyStroke] = [:]
        map.reserveCapacity(95)
        if let current {
            mergeLayoutASCIIMap(from: current, into: &map)
        }
        if let ascii, map.count < 95 {
            mergeLayoutASCIIMap(from: ascii, into: &map)
        }
        layoutCacheLock.withLock {
            cachedLayoutSourceKey = cacheKey
            cachedLayoutASCIIMap = map
        }
        return map
    }

    static let textLookupKeyCodes: [CGKeyCode] = [
        0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0A, 0x0B,
        0x0C, 0x0D, 0x0E, 0x0F, 0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17,
        0x18, 0x19, 0x1A, 0x1B, 0x1C, 0x1D, 0x1E, 0x1F, 0x20, 0x21, 0x22, 0x23,
        0x25, 0x26, 0x27, 0x28, 0x29, 0x2A, 0x2B, 0x2C, 0x2D, 0x2E, 0x2F, 0x31,
        0x32, 0x5D, 0x5E,
    ]

    static let usANSIKeyStrokes: [UInt16: TextKeyStroke] = {
        let pairs: [(String, CGKeyCode, Bool)] = [
            ("a", 0x00, false), ("A", 0x00, true), ("s", 0x01, false), ("S", 0x01, true),
            ("d", 0x02, false), ("D", 0x02, true), ("f", 0x03, false), ("F", 0x03, true),
            ("h", 0x04, false), ("H", 0x04, true), ("g", 0x05, false), ("G", 0x05, true),
            ("z", 0x06, false), ("Z", 0x06, true), ("x", 0x07, false), ("X", 0x07, true),
            ("c", 0x08, false), ("C", 0x08, true), ("v", 0x09, false), ("V", 0x09, true),
            ("b", 0x0B, false), ("B", 0x0B, true), ("q", 0x0C, false), ("Q", 0x0C, true),
            ("w", 0x0D, false), ("W", 0x0D, true), ("e", 0x0E, false), ("E", 0x0E, true),
            ("r", 0x0F, false), ("R", 0x0F, true), ("y", 0x10, false), ("Y", 0x10, true),
            ("t", 0x11, false), ("T", 0x11, true), ("1", 0x12, false), ("!", 0x12, true),
            ("2", 0x13, false), ("@", 0x13, true), ("3", 0x14, false), ("#", 0x14, true),
            ("4", 0x15, false), ("$", 0x15, true), ("6", 0x16, false), ("^", 0x16, true),
            ("5", 0x17, false), ("%", 0x17, true), ("=", 0x18, false), ("+", 0x18, true),
            ("9", 0x19, false), ("(", 0x19, true), ("7", 0x1A, false), ("&", 0x1A, true),
            ("-", 0x1B, false), ("_", 0x1B, true), ("8", 0x1C, false), ("*", 0x1C, true),
            ("0", 0x1D, false), (")", 0x1D, true), ("]", 0x1E, false), ("}", 0x1E, true),
            ("o", 0x1F, false), ("O", 0x1F, true), ("u", 0x20, false), ("U", 0x20, true),
            ("[", 0x21, false), ("{", 0x21, true), ("i", 0x22, false), ("I", 0x22, true),
            ("p", 0x23, false), ("P", 0x23, true), ("l", 0x25, false), ("L", 0x25, true),
            ("j", 0x26, false), ("J", 0x26, true), ("'", 0x27, false), ("\"", 0x27, true),
            ("k", 0x28, false), ("K", 0x28, true), (";", 0x29, false), (":", 0x29, true),
            ("\\", 0x2A, false), ("|", 0x2A, true), (",", 0x2B, false), ("<", 0x2B, true),
            ("/", 0x2C, false), ("?", 0x2C, true), ("n", 0x2D, false), ("N", 0x2D, true),
            ("m", 0x2E, false), ("M", 0x2E, true), (".", 0x2F, false), (">", 0x2F, true),
            (" ", 0x31, false), ("`", 0x32, false), ("~", 0x32, true),
        ]
        var map: [UInt16: TextKeyStroke] = [:]
        map.reserveCapacity(pairs.count)
        for (str, code, shifted) in pairs {
            map[str.utf16.first!] = TextKeyStroke(keyCode: code, flags: shifted ? .maskShift : [])
        }
        return map
    }()

    static let sideModifiers: [CGKeyCode: SideModifier] = [
        0x3B: SideModifier(generic: .maskControl, device: CGEventFlags(rawValue: 0x00000001)),
        0x3E: SideModifier(generic: .maskControl, device: CGEventFlags(rawValue: 0x00002000)),
        0x38: SideModifier(generic: .maskShift, device: CGEventFlags(rawValue: 0x00000002)),
        0x3C: SideModifier(generic: .maskShift, device: CGEventFlags(rawValue: 0x00000004)),
        0x3A: SideModifier(generic: .maskAlternate, device: CGEventFlags(rawValue: 0x00000020)),
        0x3D: SideModifier(generic: .maskAlternate, device: CGEventFlags(rawValue: 0x00000040)),
        0x37: SideModifier(generic: .maskCommand, device: CGEventFlags(rawValue: 0x00000008)),
        0x36: SideModifier(generic: .maskCommand, device: CGEventFlags(rawValue: 0x00000010)),
    ]

    static let fnKeyCode: CGKeyCode = 0x3F
    static let modifierKeys: ClosedRange<CGKeyCode> = 0x36...0x3F
    private static let nativeKeyClassificationFlags: CGEventFlags = [.maskNumericPad, .maskHelp, .maskSecondaryFn]
    static let keyClassificationFlags: [CGKeyCode: CGEventFlags] = {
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

    static let keyCodes: [String: CGKeyCode] = {
        let table = """
        KeyA,KeyS,KeyD,KeyF,KeyH,KeyG,KeyZ,KeyX,KeyC,KeyV,IntlBackslash,KeyB,KeyQ,KeyW,KeyE,KeyR,KeyY,KeyT,\
        Digit1,Digit2,Digit3,Digit4,Digit6,Digit5,Equal,Digit9,Digit7,Minus,Digit8,Digit0,BracketRight,KeyO,\
        KeyU,BracketLeft,KeyI,KeyP,Enter,KeyL,KeyJ,Quote,KeyK,Semicolon,Backslash|IntlHash,Comma,Slash,KeyN,KeyM,Period,\
        Tab,Space,Backquote,Backspace,,Escape,MetaRight,MetaLeft,ShiftLeft,CapsLock,AltLeft,ControlLeft,\
        ShiftRight,AltRight,ControlRight,Fn,F17,NumpadDecimal,,NumpadMultiply,,NumpadAdd,,NumLock,\
        AudioVolumeUp,AudioVolumeDown,AudioVolumeMute,NumpadDivide,NumpadEnter,,NumpadSubtract,F18,F19,\
        NumpadEqual,Numpad0,Numpad1,Numpad2,Numpad3,Numpad4,Numpad5,Numpad6,Numpad7,F20,Numpad8,Numpad9,\
        IntlYen,IntlRo,NumpadComma,F5,F6,F7,F3,F8,F9,Lang2|NonConvert,F11,Lang1|KanaMode|Convert,F13,F16,F14,,F10,ContextMenu,F12,,F15,\
        Insert|Help,Home,PageUp,Delete,F4,End,F2,PageDown,F1,ArrowLeft,ArrowRight,ArrowDown,ArrowUp
        """
        var map: [String: CGKeyCode] = [:]
        map.reserveCapacity(120)
        for (i, slot) in table.split(separator: ",", omittingEmptySubsequences: false).enumerated() where !slot.isEmpty {
            let code = CGKeyCode(i)
            for name in slot.split(separator: "|") {
                map[String(name)] = code
            }
        }
        return map
    }()
}
