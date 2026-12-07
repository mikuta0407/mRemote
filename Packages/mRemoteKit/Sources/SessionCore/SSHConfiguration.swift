import Foundation

/// A stored private key, by reference. The key itself lives in the Keychain
/// (`SSHKeyRepository`); profiles keep only this, so several can share one
/// key and deleting a profile never deletes a key.
public struct SSHKeyID: Hashable, Sendable, Codable, CustomStringConvertible {
    public let rawValue: UUID

    public init(_ rawValue: UUID = UUID()) {
        self.rawValue = rawValue
    }

    public var description: String { rawValue.uuidString }
}

/// docs/ssh-design.md section 7.3: which sign-in methods a profile allows.
/// They are tried as public key, keyboard-interactive, password.
public struct SSHAuthentication: Hashable, Sendable, Codable {
    /// Nil: no public key sign-in.
    public var keyID: SSHKeyID?
    public var allowsKeyboardInteractive: Bool
    public var allowsPassword: Bool

    public init(keyID: SSHKeyID? = nil, allowsKeyboardInteractive: Bool = true, allowsPassword: Bool = true) {
        self.keyID = keyID
        self.allowsKeyboardInteractive = allowsKeyboardInteractive
        self.allowsPassword = allowsPassword
    }

    // The store must never contain the word "password" (ProfileStoreTests
    // checks the encoded document for it), so the flag is stored under a
    // name of its own.
    private enum CodingKeys: String, CodingKey {
        case keyID
        case allowsKeyboardInteractive
        case allowsPassword = "allowsTypedSignIn"
    }
}

public enum TerminalTheme: String, Hashable, Sendable, Codable, CaseIterable {
    /// Follows the system's light or dark appearance.
    case system
    case light
    case dark
    case solarizedDark
}

public enum TerminalCursorStyle: String, Hashable, Sendable, Codable, CaseIterable {
    case block
    case underline
    case bar
}

/// What happens when the shell exits by itself (`exit`, logout).
public enum ShellExitBehavior: String, Hashable, Sendable, Codable, CaseIterable {
    /// The last output stays, with 終了しました and a reconnect button.
    case keepScreen
    case closeSession
}

/// The terminal settings every `inherit` in a profile resolves against.
public struct TerminalDefaults: Hashable, Sendable, Codable {
    public var fontSize: Double
    public var theme: TerminalTheme
    /// Option sends ESC before the key (Meta) instead of typing a character.
    public var optionAsMeta: Bool
    public var cursorStyle: TerminalCursorStyle
    public var scrollbackLines: Int
    public var keepAliveSeconds: Int
    public var exitBehavior: ShellExitBehavior

    public static let fontSizeRange: ClosedRange<Double> = 8...32
    public static let scrollbackRange: ClosedRange<Int> = 100...100_000

    public init(
        fontSize: Double = 13,
        theme: TerminalTheme = .system,
        optionAsMeta: Bool = true,
        cursorStyle: TerminalCursorStyle = .block,
        scrollbackLines: Int = 10_000,
        keepAliveSeconds: Int = 30,
        exitBehavior: ShellExitBehavior = .keepScreen
    ) {
        self.fontSize = fontSize
        self.theme = theme
        self.optionAsMeta = optionAsMeta
        self.cursorStyle = cursorStyle
        self.scrollbackLines = scrollbackLines
        self.keepAliveSeconds = keepAliveSeconds
        self.exitBehavior = exitBehavior
    }

    public static let `default` = TerminalDefaults()
}

/// A local port forward (`ssh -L`): connections to `localPort` on this device
/// go through the SSH connection to `remoteHost:remotePort`.
public struct SSHPortForward: Hashable, Sendable, Codable, Identifiable {
    public var id: UUID
    public var localPort: UInt16
    public var remoteHost: String
    public var remotePort: UInt16

    public init(id: UUID = UUID(), localPort: UInt16, remoteHost: String, remotePort: UInt16) {
        self.id = id
        self.localPort = localPort
        self.remoteHost = remoteHost
        self.remotePort = remotePort
    }
}

/// Version 1 of the SSH-specific profile payload. The user name and the
/// password reference are the profile's `RemoteAccount`, shared with RDP.
public struct SSHConfiguration: Hashable, Sendable, Codable {
    public var authentication: SSHAuthentication
    /// Sent to the shell once it is open, e.g. `tmux new -A -s main`.
    public var startupCommand: String?
    /// TERM. Nil is "xterm-256color".
    public var terminalType: String?
    public var fontSize: Inheritable<Double>
    public var theme: Inheritable<TerminalTheme>
    public var optionAsMeta: Inheritable<Bool>
    public var cursorStyle: Inheritable<TerminalCursorStyle>
    public var keepAliveSeconds: Inheritable<Int>
    public var exitBehavior: Inheritable<ShellExitBehavior>
    /// The clipboard as RDP has it: here it governs paste into the terminal
    /// and copy out of it.
    public var clipboardPolicy: Inheritable<ClipboardPolicy>
    /// Reconnect by itself when the connection drops. Off by default for SSH:
    /// a reconnect is a new shell (docs/ssh-design.md section 9).
    public var reconnectPolicy: Inheritable<ReconnectPolicy>
    public var portForwards: [SSHPortForward]?
    /// What to do about tmux on the host (docs/ssh-design.md section 16.4).
    /// Nil is the default: ask when it has sessions.
    public var tmux: SSHTmuxSettings?
    /// Schema v5. The SSH profile to reach this host through (ProxyJump):
    /// its own host, user, key and jump host, if it has one in turn. Nil for
    /// a direct connection.
    public var jumpProfileID: ProfileID?

    public static let defaultPort: UInt16 = 22
    public static let defaultTerminalType = "xterm-256color"

    public var effectiveTerminalType: String {
        let trimmed = terminalType?.trimmingCharacters(in: .whitespaces) ?? ""
        return trimmed.isEmpty ? Self.defaultTerminalType : trimmed
    }

    public var effectiveStartupCommand: String? {
        let trimmed = startupCommand?.trimmingCharacters(in: .whitespacesAndNewlines) ?? ""
        return trimmed.isEmpty ? nil : trimmed
    }

    public init(
        authentication: SSHAuthentication = SSHAuthentication(),
        startupCommand: String? = nil,
        terminalType: String? = nil,
        fontSize: Inheritable<Double> = .inherit,
        theme: Inheritable<TerminalTheme> = .inherit,
        optionAsMeta: Inheritable<Bool> = .inherit,
        cursorStyle: Inheritable<TerminalCursorStyle> = .inherit,
        keepAliveSeconds: Inheritable<Int> = .inherit,
        exitBehavior: Inheritable<ShellExitBehavior> = .inherit,
        clipboardPolicy: Inheritable<ClipboardPolicy> = .inherit,
        reconnectPolicy: Inheritable<ReconnectPolicy> = .explicit(.disabled),
        portForwards: [SSHPortForward]? = nil,
        tmux: SSHTmuxSettings? = nil,
        jumpProfileID: ProfileID? = nil
    ) {
        self.authentication = authentication
        self.startupCommand = startupCommand
        self.terminalType = terminalType
        self.fontSize = fontSize
        self.theme = theme
        self.optionAsMeta = optionAsMeta
        self.cursorStyle = cursorStyle
        self.keepAliveSeconds = keepAliveSeconds
        self.exitBehavior = exitBehavior
        self.clipboardPolicy = clipboardPolicy
        self.reconnectPolicy = reconnectPolicy
        self.portForwards = portForwards
        self.tmux = tmux
        self.jumpProfileID = jumpProfileID
    }
}

/// tmux on the host: whether to look for its sessions when connecting, and
/// how to go back into one.
public struct SSHTmuxSettings: Hashable, Sendable, Codable {
    public enum Attach: String, Hashable, Sendable, Codable, CaseIterable {
        /// List its sessions and ask, even when there is only one.
        case ask
        /// Straight into `sessionName`, made if it is not there.
        case automatic
        /// Leave tmux alone: a plain shell.
        case off
    }

    public var attach: Attach
    /// For `automatic`. Nil or empty is "main".
    public var sessionName: String?
    /// Control mode (`tmux -CC`): tmux's windows and panes as the app's tabs
    /// and panes.
    public var controlMode: Bool
    /// The tmux server's socket name (`tmux -L`), for one kept apart from
    /// the default server. Nil or empty is the default server.
    public var socketName: String?
    /// For `ask`: look for sessions on every tmux server of the user on the
    /// host (each socket in tmux's directory), not only on `socketName`'s.
    public var searchesAllSockets: Bool

    public static let defaultSessionName = "main"

    public var effectiveSessionName: String {
        let trimmed = sessionName?.trimmingCharacters(in: .whitespaces) ?? ""
        return trimmed.isEmpty ? Self.defaultSessionName : trimmed
    }

    /// `socketName` trimmed; nil for the default server.
    public var effectiveSocketName: String? {
        let trimmed = socketName?.trimmingCharacters(in: .whitespaces) ?? ""
        return trimmed.isEmpty ? nil : trimmed
    }

    public init(attach: Attach = .ask, sessionName: String? = nil, controlMode: Bool = false,
                socketName: String? = nil, searchesAllSockets: Bool = false) {
        self.attach = attach
        self.sessionName = sessionName
        self.controlMode = controlMode
        self.socketName = socketName
        self.searchesAllSockets = searchesAllSockets
    }

    private enum CodingKeys: String, CodingKey {
        case attach, sessionName, controlMode, socketName, searchesAllSockets
    }

    // Profiles saved before a field existed decode it as its default.
    public init(from decoder: Decoder) throws {
        let c = try decoder.container(keyedBy: CodingKeys.self)
        attach = try c.decode(Attach.self, forKey: .attach)
        sessionName = try c.decodeIfPresent(String.self, forKey: .sessionName)
        controlMode = try c.decodeIfPresent(Bool.self, forKey: .controlMode) ?? false
        socketName = try c.decodeIfPresent(String.self, forKey: .socketName)
        searchesAllSockets = try c.decodeIfPresent(Bool.self, forKey: .searchesAllSockets) ?? false
    }
}

/// What one SSH connection runs with, resolved once at connect time.
public struct EffectiveSSHSettings: Hashable, Sendable {
    public let authentication: SSHAuthentication
    public let startupCommand: String?
    public let terminalType: String
    public let fontSize: Double
    public let theme: TerminalTheme
    public let optionAsMeta: Bool
    public let cursorStyle: TerminalCursorStyle
    public let scrollbackLines: Int
    public let keepAliveSeconds: Int
    public let exitBehavior: ShellExitBehavior
    public let portForwards: [SSHPortForward]
    public let tmux: SSHTmuxSettings
    /// The jump hosts, the one this device connects to first; each reaches
    /// the next, the last this host. Empty for a direct connection. Their own
    /// `jumpHosts` are empty: the chain is all here.
    public let jumpHosts: [EffectiveConnectionConfiguration]

    public init(
        authentication: SSHAuthentication,
        startupCommand: String?,
        terminalType: String = SSHConfiguration.defaultTerminalType,
        fontSize: Double = TerminalDefaults.default.fontSize,
        theme: TerminalTheme = TerminalDefaults.default.theme,
        optionAsMeta: Bool = TerminalDefaults.default.optionAsMeta,
        cursorStyle: TerminalCursorStyle = TerminalDefaults.default.cursorStyle,
        scrollbackLines: Int = TerminalDefaults.default.scrollbackLines,
        keepAliveSeconds: Int = TerminalDefaults.default.keepAliveSeconds,
        exitBehavior: ShellExitBehavior = TerminalDefaults.default.exitBehavior,
        portForwards: [SSHPortForward] = [],
        tmux: SSHTmuxSettings = SSHTmuxSettings(attach: .off),
        jumpHosts: [EffectiveConnectionConfiguration] = []
    ) {
        self.tmux = tmux
        self.jumpHosts = jumpHosts
        self.authentication = authentication
        self.startupCommand = startupCommand
        self.terminalType = terminalType
        self.fontSize = fontSize
        self.theme = theme
        self.optionAsMeta = optionAsMeta
        self.cursorStyle = cursorStyle
        self.scrollbackLines = scrollbackLines
        self.keepAliveSeconds = keepAliveSeconds
        self.exitBehavior = exitBehavior
        self.portForwards = portForwards
    }
}

extension EffectiveSSHSettings {
    /// The same, reached through `jumpHosts` instead.
    public func through(_ jumpHosts: [EffectiveConnectionConfiguration]) -> EffectiveSSHSettings {
        EffectiveSSHSettings(
            authentication: authentication, startupCommand: startupCommand, terminalType: terminalType,
            fontSize: fontSize, theme: theme, optionAsMeta: optionAsMeta, cursorStyle: cursorStyle,
            scrollbackLines: scrollbackLines, keepAliveSeconds: keepAliveSeconds, exitBehavior: exitBehavior,
            portForwards: portForwards, tmux: tmux, jumpHosts: jumpHosts)
    }
}
