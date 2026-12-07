import Foundation

/// A Mac's own Screen Sharing (Apple Remote Desktop's protocol, port 5900),
/// docs/screen-sharing-design.md. The protocol itself comes from Marionette
/// (Packages/ScreenSharingKit) and runs on iOS 26 and later.
public struct ScreenSharingConfiguration: Hashable, Sendable, Codable {
    public static let defaultPort: UInt16 = 5900

    /// The Mac's two modes (macOS 14 and later offer High Performance).
    public enum Mode: String, Hashable, Sendable, Codable, CaseIterable {
        /// High Performance where the Mac and the network allow it,
        /// Standard otherwise.
        case automatic
        /// HEVC 4:4:4 video over UDP (H.264 where the device cannot decode
        /// it), with sound and a display sized to this device. Needs a direct
        /// path to the Mac: no proxy.
        case highPerformance
        /// The Mac's physical displays over the one TCP connection.
        case standard
    }

    /// Standard mode's picture.
    public enum Quality: String, Hashable, Sendable, Codable, CaseIterable {
        /// Lowers quality as the network slows.
        case adaptive
        /// Every pixel as it is.
        case full
    }

    /// When someone is signed in to the Mac and the account is another one.
    public enum SessionChoice: String, Hashable, Sendable, Codable, CaseIterable {
        /// Ask each time.
        case ask
        /// Ask the person at the Mac to share their screen.
        case shareScreen
        /// Sign in to a session of this account's own, in the background.
        case ownSession
    }

    /// High Performance: where the Mac draws.
    public enum Displays: String, Hashable, Sendable, Codable, CaseIterable {
        /// A virtual display the size of this device's screen (Retina).
        case fitDevice
        /// The Mac's own displays, as they are.
        case macDisplays
    }

    public var mode: Mode
    public var quality: Quality
    public var sessionChoice: SessionChoice
    public var displays: Displays
    /// Standard mode: blank the Mac's screen while connected.
    public var curtain: Bool
    /// Watch only; nothing is sent to the Mac.
    public var observeOnly: Bool
    /// The desktop settings RDP has too, over the global defaults.
    public var audioPlayback: Inheritable<Bool>
    public var clipboardPolicy: Inheritable<ClipboardPolicy>
    /// Which characters the keys type: Screen Sharing sends characters.
    public var keyboardLayout: Inheritable<KeyboardLayoutPreference>
    public var scrollDirection: Inheritable<ScrollDirection>

    public init(
        mode: Mode = .automatic,
        quality: Quality = .adaptive,
        sessionChoice: SessionChoice = .ask,
        displays: Displays = .fitDevice,
        curtain: Bool = false,
        observeOnly: Bool = false,
        audioPlayback: Inheritable<Bool> = .inherit,
        clipboardPolicy: Inheritable<ClipboardPolicy> = .inherit,
        keyboardLayout: Inheritable<KeyboardLayoutPreference> = .inherit,
        scrollDirection: Inheritable<ScrollDirection> = .inherit
    ) {
        self.mode = mode
        self.quality = quality
        self.sessionChoice = sessionChoice
        self.displays = displays
        self.curtain = curtain
        self.observeOnly = observeOnly
        self.audioPlayback = audioPlayback
        self.clipboardPolicy = clipboardPolicy
        self.keyboardLayout = keyboardLayout
        self.scrollDirection = scrollDirection
    }

    private enum CodingKeys: String, CodingKey {
        case mode, quality, sessionChoice, displays, curtain, observeOnly
        case audioPlayback, clipboardPolicy, keyboardLayout, scrollDirection
    }

    /// Every field may be absent, so a later field needs no migration.
    public init(from decoder: any Decoder) throws {
        let container = try decoder.container(keyedBy: CodingKeys.self)
        let defaults = ScreenSharingConfiguration()
        mode = try container.decodeIfPresent(Mode.self, forKey: .mode) ?? defaults.mode
        quality = try container.decodeIfPresent(Quality.self, forKey: .quality) ?? defaults.quality
        sessionChoice = try container.decodeIfPresent(SessionChoice.self, forKey: .sessionChoice) ?? defaults.sessionChoice
        displays = try container.decodeIfPresent(Displays.self, forKey: .displays) ?? defaults.displays
        curtain = try container.decodeIfPresent(Bool.self, forKey: .curtain) ?? defaults.curtain
        observeOnly = try container.decodeIfPresent(Bool.self, forKey: .observeOnly) ?? defaults.observeOnly
        audioPlayback = try container.decodeIfPresent(Inheritable<Bool>.self, forKey: .audioPlayback) ?? .inherit
        clipboardPolicy = try container.decodeIfPresent(Inheritable<ClipboardPolicy>.self, forKey: .clipboardPolicy) ?? .inherit
        keyboardLayout = try container.decodeIfPresent(Inheritable<KeyboardLayoutPreference>.self, forKey: .keyboardLayout) ?? .inherit
        scrollDirection = try container.decodeIfPresent(Inheritable<ScrollDirection>.self, forKey: .scrollDirection) ?? .inherit
    }
}
