import Foundation

/// A saved proxy, by reference. Profiles keep only this, so several can share
/// one proxy and editing it changes all of them.
public struct ProxyID: Hashable, Sendable, Codable, CustomStringConvertible {
    public let rawValue: UUID

    public init(_ rawValue: UUID = UUID()) {
        self.rawValue = rawValue
    }

    public var description: String { rawValue.uuidString }
}

public enum ProxyKind: String, Hashable, Sendable, Codable, CaseIterable {
    /// RFC 1928. The proxy resolves the destination's name, so a name only
    /// the proxy's side knows works.
    case socks5
    /// An OpenVPN tunnel the app itself opens (schema v7): only mRemote's
    /// connections go through it, not the device's. host and port are the
    /// profile's first remote, for show.
    case openVPN
    /// A SoftEther VPN tunnel over its own protocol (schema v7), likewise.
    case softEther

    public var defaultPort: UInt16 {
        switch self {
        case .socks5: return 1080
        case .openVPN: return 1194
        case .softEther: return 443
        }
    }

    /// Whether this is an in-app VPN rather than a proxy somewhere else.
    public var isVPN: Bool { self != .socks5 }
}

/// What an in-app VPN needs beyond host and port. The secrets - the whole
/// `.ovpn` text (it carries keys), passwords - live in the Keychain under the
/// references here, never in the store or in iCloud's key-value sync.
public struct VPNConfiguration: Hashable, Sendable, Codable {
    /// OpenVPN: the `.ovpn` file as imported.
    public var profile: CredentialReference?
    /// What the file was called, for show.
    public var profileName: String
    /// OpenVPN: the profile signs in with a user name and password
    /// (auth-user-pass). SoftEther always does.
    public var usesPassword: Bool
    public var username: String
    public var password: CredentialReference?
    /// OpenVPN: the passphrase of an encrypted `<key>`.
    public var keyPassphrase: CredentialReference?
    /// SoftEther: the virtual hub.
    public var hub: String
    /// SoftEther: the server certificate the user accepted (SHA-256, hex),
    /// since such servers mostly have a self-signed one.
    public var trustedCertificateSHA256: String?

    public init(
        profile: CredentialReference? = nil,
        profileName: String = "",
        usesPassword: Bool = false,
        username: String = "",
        password: CredentialReference? = nil,
        keyPassphrase: CredentialReference? = nil,
        hub: String = "",
        trustedCertificateSHA256: String? = nil
    ) {
        self.profile = profile
        self.profileName = profileName
        self.usesPassword = usesPassword
        self.username = username
        self.password = password
        self.keyPassphrase = keyPassphrase
        self.hub = hub
        self.trustedCertificateSHA256 = trustedCertificateSHA256
    }

    /// Every Keychain item this configuration owns, to delete with it.
    public var secrets: [CredentialReference] {
        [profile, password, keyPassphrase].compactMap { $0 }
    }
}

/// How the app signs in at the proxy. Only `none` today; a user name and a
/// Keychain password (RFC 1929) would be another case here, and the bridges
/// already reserve the fields for it.
public enum ProxyAuthentication: Hashable, Sendable, Codable {
    case none
}

/// A proxy the user saved once and picks from any connection, RDP or SSH,
/// as Windows App does with its saved accounts.
public struct ProxyServer: Identifiable, Hashable, Sendable, Codable {
    public var id: ProxyID
    /// What the pickers show. Falls back to host:port when empty.
    public var name: String
    public var kind: ProxyKind
    public var host: String
    public var port: UInt16
    public var authentication: ProxyAuthentication
    /// Set exactly when `kind.isVPN`.
    public var vpn: VPNConfiguration?

    public init(
        id: ProxyID = ProxyID(),
        name: String = "",
        kind: ProxyKind = .socks5,
        host: String,
        port: UInt16 = ProxyKind.socks5.defaultPort,
        authentication: ProxyAuthentication = .none,
        vpn: VPNConfiguration? = nil
    ) {
        self.id = id
        self.name = name
        self.kind = kind
        self.host = host
        self.port = port
        self.authentication = authentication
        self.vpn = vpn
    }

    public var address: String {
        let shown = host.contains(":") ? "[\(host)]" : host
        return "\(shown):\(port)"
    }

    public var displayName: String {
        let trimmed = name.trimmingCharacters(in: .whitespacesAndNewlines)
        return trimmed.isEmpty ? address : trimmed
    }
}
