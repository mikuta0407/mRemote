import Foundation

/// What the editor shows of an imported `.ovpn`, and what it asks for. The
/// full reading is the VPN engine's (bridge/vpn/src/openvpn_config.c); this
/// only looks at a few lines, so a profile it accepts may still be refused
/// when the tunnel opens.
public struct OpenVPNProfileSummary: Hashable, Sendable {
    public struct Remote: Hashable, Sendable {
        public var host: String
        public var port: UInt16
        public var proto: String

        public init(host: String, port: UInt16, proto: String) {
            self.host = host
            self.port = port
            self.proto = proto
        }
    }

    public var remotes: [Remote] = []
    /// auth-user-pass: a user name and password are asked for.
    public var usesPassword = false
    /// The inline <key> is encrypted: its passphrase is asked for.
    public var hasEncryptedKey = false
    public var hasClientCertificate = false

    /// Nil when the text is not an OpenVPN client profile at all.
    public init?(_ text: String) {
        var defaultPort: UInt16 = 1194
        var defaultProto = "udp"
        var inBlock: String?
        var isClient = false
        var pending: [(String, UInt16?, String?)] = []
        for rawLine in text.split(omittingEmptySubsequences: false, whereSeparator: \.isNewline) {
            let line = rawLine.trimmingCharacters(in: .whitespaces)
            if let block = inBlock {
                if line.lowercased() == "</\(block)>" {
                    inBlock = nil
                } else if block == "key", line.contains("ENCRYPTED") {
                    hasEncryptedKey = true
                }
                continue
            }
            if line.hasPrefix("<"), line.hasSuffix(">"), !line.hasPrefix("</") {
                let name = String(line.dropFirst().dropLast()).lowercased()
                inBlock = name
                if name == "cert" { hasClientCertificate = true }
                continue
            }
            if line.isEmpty || line.hasPrefix("#") || line.hasPrefix(";") { continue }
            let words = line.split(whereSeparator: { $0 == " " || $0 == "\t" }).map(String.init)
            guard let directive = words.first?.lowercased() else { continue }
            switch directive {
            case "client", "tls-client":
                isClient = true
            case "remote" where words.count >= 2:
                pending.append((words[1], words.count >= 3 ? UInt16(words[2]) : nil,
                                words.count >= 4 ? words[3].lowercased() : nil))
            case "port" where words.count >= 2:
                defaultPort = UInt16(words[1]) ?? defaultPort
            case "proto" where words.count >= 2:
                defaultProto = words[1].lowercased()
            case "auth-user-pass":
                usesPassword = true
            case "cert":
                hasClientCertificate = true
            default:
                break
            }
        }
        guard isClient || !pending.isEmpty else { return nil }
        remotes = pending.map { host, port, proto in
            let name = (proto ?? defaultProto).hasPrefix("tcp") ? "tcp" : "udp"
            return Remote(host: host, port: port ?? defaultPort, proto: name)
        }
        guard !remotes.isEmpty else { return nil }
    }

    /// "vpn.example.com:1194 (UDP)", for the list.
    public var firstRemoteDescription: String {
        guard let remote = remotes.first else { return "" }
        let host = remote.host.contains(":") ? "[\(remote.host)]" : remote.host
        return "\(host):\(remote.port) (\(remote.proto.uppercased()))"
    }
}
