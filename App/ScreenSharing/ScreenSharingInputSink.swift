import Foundation
import InputCore
import RemoteDesktopCore
import SessionCore

/// Where the Mac's displays sit in the one desktop the surface shows: the
/// layout's bounds moved to the origin. Shared by the compositor, which
/// draws each display there, and the input sink, which maps a point back.
@available(iOS 26.0, macCatalyst 26.0, *)
final class ScreenSharingGeometry: @unchecked Sendable {
    struct Placement: Sendable {
        let display: DisplayID
        /// In the composite desktop.
        let rect: SessionCore.PixelRect
    }

    private let lock = NSLock()
    private var generation: UInt64 = 0
    private var placements: [Placement] = []

    /// The composite's size.
    func apply(_ layout: DesktopLayout) -> (width: Int, height: Int) {
        let bounds = layout.bounds
        let placed = layout.displays.filter { $0.state != .unavailable }.map { display in
            Placement(display: display.id, rect: SessionCore.PixelRect(
                x: display.frameInDesktop.x - bounds.x, y: display.frameInDesktop.y - bounds.y,
                width: display.frameInDesktop.width, height: display.frameInDesktop.height))
        }
        lock.withLock {
            generation = layout.generation
            placements = placed
        }
        return (bounds.width, bounds.height)
    }

    func placement(of display: DisplayID) -> Placement? {
        lock.withLock { placements.first { $0.display == display } }
    }

    /// The display under a desktop point, the point inside it, and the
    /// layout it was worked out against. A point between displays goes to
    /// the nearest one, clamped, so a drag off an edge still ends.
    func locate(_ point: SessionCore.PixelPoint) -> (display: DisplayID, position: RemoteDesktopCore.PixelPoint, generation: UInt64)? {
        lock.withLock {
            guard !placements.isEmpty else { return nil }
            let target = placements.first {
                point.x >= $0.rect.x && point.x < $0.rect.maxX && point.y >= $0.rect.y && point.y < $0.rect.maxY
            } ?? placements.min { distance(point, $0.rect) < distance(point, $1.rect) }!
            let x = min(max(point.x, target.rect.x), target.rect.maxX - 1) - target.rect.x
            let y = min(max(point.y, target.rect.y), target.rect.maxY - 1) - target.rect.y
            return (target.display, RemoteDesktopCore.PixelPoint(x: Double(x), y: Double(y)), generation)
        }
    }

    private func distance(_ point: SessionCore.PixelPoint, _ rect: SessionCore.PixelRect) -> Int {
        let dx = point.x < rect.x ? rect.x - point.x : max(0, point.x - (rect.maxX - 1))
        let dy = point.y < rect.y ? rect.y - point.y : max(0, point.y - (rect.maxY - 1))
        return dx * dx + dy * dy
    }
}

/// mRemote's input, as Marionette's `InputEvent`s for the Mac.
///
/// Apple's protocol carries keys as the characters they type (X11 keysyms),
/// not as positions, so a key's characters are worked out here from the
/// keyboard layout the connection uses (JIS unless it says US): the Mac then
/// types what the key says. Shortcuts go as the key's character without
/// modifiers, as on the Mac. Eisu and Kana have no keysym the Mac acts on.
@available(iOS 26.0, macCatalyst 26.0, *)
final class ScreenSharingInputSink: MacInputSink, @unchecked Sendable {
    private let lock = NSLock()
    private var target: (any InputSink)?
    private var modifiers: KeyModifiers = []
    private var buttons: PointerButtons = []
    private var lastPoint = SessionCore.PixelPoint(x: 0, y: 0)
    /// A high surrogate from the software keyboard, waiting for its pair.
    private var pendingHighSurrogate: UInt16?
    private var scrollGesture = false
    let geometry: ScreenSharingGeometry
    private let layout: KeyCharacters.Layout

    init(geometry: ScreenSharingGeometry, keyboardLayout: KeyboardLayoutPreference) {
        self.geometry = geometry
        layout = keyboardLayout == .us ? .us : .jis
    }

    /// The session's sink once connected; nil drops everything.
    func setTarget(_ sink: (any InputSink)?) {
        let previous = lock.withLock { () -> (any InputSink)? in
            let previous = target
            target = sink
            modifiers = []
            buttons = []
            pendingHighSurrogate = nil
            return previous
        }
        previous?.send(.releaseAll)
    }

    var acceptsInput: Bool { lock.withLock { target != nil } }

    private func deliver(_ event: InputEvent) {
        let sink = lock.withLock { target }
        sink?.send(event)
    }

    // MARK: Pointer

    func send(_ input: SessionCore.PointerInput) {
        switch input {
        case .move(let point):
            lock.withLock { lastPoint = point }
            sendPointer(at: point)
        case let .button(button, transition, point):
            let flag: PointerButtons = switch button {
            case .left: .primary
            case .right: .secondary
            case .middle: .middle
            }
            lock.withLock {
                lastPoint = point
                if transition == .down { buttons.insert(flag) } else { buttons.remove(flag) }
            }
            sendPointer(at: point)
        case let .scroll(horizontal, vertical):
            // Wheel notches (RDP's 120 per notch), positive up and left as
            // Windows has it; Marionette's positive reveals what is above.
            let point = lock.withLock { lastPoint }
            guard let place = geometry.locate(point) else { return }
            deliver(.scroll(ScrollEvent(
                display: place.display, position: place.position,
                deltaX: -Double(horizontal) / 120, deltaY: Double(vertical) / 120,
                isPrecise: false, modifiers: lock.withLock { modifiers }, layoutGeneration: place.generation)))
        }
    }

    private func sendPointer(at point: SessionCore.PixelPoint) {
        guard let place = geometry.locate(point) else { return }
        let held = lock.withLock { buttons }
        deliver(.pointer(PointerEvent(
            display: place.display, position: place.position, buttons: held, layoutGeneration: place.generation)))
    }

    // MARK: Keys

    func send(_ input: KeyboardInput) {
        let key = KeyCode(rawValue: input.usage)
        let (held, characters) = lock.withLock { () -> (KeyModifiers, KeyCharacters.Pair?) in
            if let modifier = key.modifier {
                if modifier == .capsLock {
                    if input.transition == .down { modifiers.formSymmetricDifference(.capsLock) }
                } else if input.transition == .down {
                    modifiers.insert(modifier)
                } else {
                    modifiers.remove(modifier)
                }
            }
            return (modifiers, KeyCharacters.pair(for: input.usage, layout: layout))
        }
        let shifted = held.hasShift != (held.contains(.capsLock) && characters?.plain.isLetter == true)
        let typed = characters.map { String(shifted ? $0.shifted : $0.plain) }
        deliver(.key(KeyEvent(
            key: key,
            characters: held.hasCommand || held.hasControl || held.hasOption ? nil : typed,
            charactersIgnoringModifiers: characters.map { String(held.hasShift ? $0.shifted : $0.plain) },
            modifiers: held,
            phase: input.transition == .down ? .down : .up,
            isRepeat: input.isRepeat)))
    }

    func send(unicode codeUnit: UInt16) {
        let text: String? = lock.withLock {
            if UTF16.isLeadSurrogate(codeUnit) {
                pendingHighSurrogate = codeUnit
                return nil
            }
            defer { pendingHighSurrogate = nil }
            if UTF16.isTrailSurrogate(codeUnit), let high = pendingHighSurrogate {
                return String(utf16CodeUnits: [high, codeUnit], count: 2)
            }
            return String(utf16CodeUnits: [codeUnit], count: 1)
        }
        if let text { deliver(.text(text)) }
    }

    // MARK: The Mac's own input

    var acceptsMacInput: Bool { acceptsInput }
    var acceptsMacScroll: Bool { acceptsInput }
    var acceptsMacGestures: Bool { acceptsInput }

    /// Catalyst's AppKit keys: the HID usage behind the Mac key code.
    func send(macKey input: MacKeyInput) {
        guard let usage = MacVirtualKey.usage(for: input.keyCode) else { return }
        send(KeyboardInput(usage: usage, transition: input.transition, isRepeat: input.isRepeat))
    }

    func syncMacModifiers(_ flags: UInt64) {
        // Each modifier this side believes held but the flags do not: up.
        let held = lock.withLock { modifiers }
        for (modifier, usage, bit) in Self.modifierBits where held.contains(modifier) && flags & bit == 0 {
            send(KeyboardInput(usage: usage, transition: .up))
        }
    }

    /// NSEvent's device-dependent bits for each side's modifier.
    private static let modifierBits: [(KeyModifiers, UInt16, UInt64)] = [
        (.leftControl, 0xE0, 0x0001), (.leftShift, 0xE1, 0x0002), (.rightShift, 0xE5, 0x0004),
        (.leftCommand, 0xE3, 0x0008), (.rightCommand, 0xE7, 0x0010), (.leftOption, 0xE2, 0x0020),
        (.rightOption, 0xE6, 0x0040), (.rightControl, 0xE4, 0x2000),
    ]

    func send(macScroll input: MacScrollInput) {
        let point = lock.withLock { lastPoint }
        guard let place = geometry.locate(point) else { return }
        // AppKit's deltas move content with the fingers, as Marionette's do.
        deliver(.scroll(ScrollEvent(
            display: place.display, position: place.position,
            deltaX: input.deltaX, deltaY: input.deltaY, isPrecise: input.isPrecise,
            phase: Self.phase(input.phase), momentumPhase: Self.phase(input.momentumPhase),
            modifiers: lock.withLock { modifiers }, layoutGeneration: place.generation)))
    }

    func send(macGesture input: MacGestureInput) {
        let point = lock.withLock { lastPoint }
        guard let place = geometry.locate(point) else { return }
        let phase = input.phase.map { Self.phase($0.rawValue) } ?? ScrollEvent.Phase.none
        let kind: GestureEvent.Kind
        switch input.kind {
        case .magnify: kind = .magnify(input.value)
        case .rotate: kind = .rotate(input.value)
        case .smartZoom: kind = .smartMagnify
        case .dockHorizontal, .dockVertical:
            // The Dock's own swipe does not travel over Screen Sharing; the
            // shortcut that does the same goes when the swipe ends.
            guard input.phase == .ended, abs(input.value) >= 0.15 else { return }
            let horizontal = input.kind == .dockHorizontal
            // Positive is the fingers moving left (up): as MacSwipeDirection.
            let arrow: UInt16 = horizontal ? (input.value > 0 ? 0x4F : 0x50) : (input.value > 0 ? 0x52 : 0x51)
            send(KeyboardInput(usage: 0xE0, transition: .down))
            send(KeyboardInput(usage: arrow, transition: .down))
            send(KeyboardInput(usage: arrow, transition: .up))
            send(KeyboardInput(usage: 0xE0, transition: .up))
            return
        }
        deliver(.gesture(GestureEvent(
            kind: kind, phase: phase, display: place.display, position: place.position,
            layoutGeneration: place.generation)))
    }

    /// NSEvent.Phase bits.
    private static func phase(_ bits: UInt8) -> ScrollEvent.Phase {
        switch bits {
        case 1, 128: return .began      // began, mayBegin
        case 2, 4: return .changed      // stationary, changed
        case 8: return .ended
        case 16: return .cancelled
        default: return .none
        }
    }
}

/// What a key types, by HID usage, on the two layouts mRemote knows.
enum KeyCharacters {
    enum Layout { case us, jis }
    struct Pair { let plain: Character; let shifted: Character }

    static func pair(for usage: UInt16, layout: Layout) -> Pair? {
        if (0x04...0x1D).contains(usage) {
            let letter = UInt8(ascii: "a") + UInt8(usage - 0x04)
            return Pair(plain: Character(UnicodeScalar(letter)), shifted: Character(UnicodeScalar(letter - 32)))
        }
        let table = layout == .us ? us : jis
        guard let entry = table[usage] else { return nil }
        return Pair(plain: entry.0, shifted: entry.1)
    }

    private static let digits: [UInt16: (Character, Character)] = [
        0x1E: ("1", "!"), 0x1F: ("2", "@"), 0x20: ("3", "#"), 0x21: ("4", "$"), 0x22: ("5", "%"),
        0x23: ("6", "^"), 0x24: ("7", "&"), 0x25: ("8", "*"), 0x26: ("9", "("), 0x27: ("0", ")"),
    ]
    private static let shared: [UInt16: (Character, Character)] = [
        0x2C: (" ", " "),
        0x54: ("/", "/"), 0x55: ("*", "*"), 0x56: ("-", "-"), 0x57: ("+", "+"),
        0x59: ("1", "1"), 0x5A: ("2", "2"), 0x5B: ("3", "3"), 0x5C: ("4", "4"), 0x5D: ("5", "5"),
        0x5E: ("6", "6"), 0x5F: ("7", "7"), 0x60: ("8", "8"), 0x61: ("9", "9"), 0x62: ("0", "0"),
        0x63: (".", "."), 0x67: ("=", "="), 0x85: (",", ","),
    ]
    static let us: [UInt16: (Character, Character)] = digits.merging(shared) { a, _ in a }.merging([
        0x2D: ("-", "_"), 0x2E: ("=", "+"), 0x2F: ("[", "{"), 0x30: ("]", "}"), 0x31: ("\\", "|"),
        0x32: ("\\", "|"), 0x33: (";", ":"), 0x34: ("'", "\""), 0x35: ("`", "~"), 0x36: (",", "<"),
        0x37: (".", ">"), 0x38: ("/", "?"), 0x64: ("\\", "|"),
    ]) { a, _ in a }
    static let jis: [UInt16: (Character, Character)] = shared.merging([
        0x1E: ("1", "!"), 0x1F: ("2", "\""), 0x20: ("3", "#"), 0x21: ("4", "$"), 0x22: ("5", "%"),
        0x23: ("6", "&"), 0x24: ("7", "'"), 0x25: ("8", "("), 0x26: ("9", ")"), 0x27: ("0", "0"),
        0x2D: ("-", "="), 0x2E: ("^", "~"), 0x2F: ("@", "`"), 0x30: ("[", "{"), 0x31: ("]", "}"),
        0x32: ("]", "}"), 0x33: (";", "+"), 0x34: (":", "*"), 0x35: ("`", "~"), 0x36: (",", "<"),
        0x37: (".", ">"), 0x38: ("/", "?"), 0x87: ("\\", "_"), 0x89: ("¥", "|"),
    ]) { a, _ in a }
}
