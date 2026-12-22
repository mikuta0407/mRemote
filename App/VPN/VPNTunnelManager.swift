import AppleAdapters
import Foundation
import SessionCore

/// A session's hold on a tunnel. Release it when the connection ends; the
/// tunnel closes 30 s after its last lease (docs/vpn-design.md 7.2).
final class VPNLease: @unchecked Sendable {
    let endpoint: VPNEndpoint
    private let tunnel: VPNTunnel
    private let release: @Sendable () -> Void
    private let lock = NSLock()
    private var released = false

    fileprivate init(endpoint: VPNEndpoint, tunnel: VPNTunnel, release: @escaping @Sendable () -> Void) {
        self.endpoint = endpoint
        self.tunnel = tunnel
        self.release = release
    }

    /// Why the tunnel closed, nil while it is open: a session that lost its
    /// connection reports this rather than a network error.
    var closedFailure: VPNFailure? { tunnel.closedFailure }

    func end() {
        lock.lock()
        let first = !released
        released = true
        lock.unlock()
        if first { release() }
    }

    deinit { end() }
}

/// One tunnel per saved VPN, shared by every connection that uses it.
actor VPNTunnelManager {
    static let shared = VPNTunnelManager()

    private struct Entry {
        let tunnel: VPNTunnel
        /// Set while it is opening, so a second connection waits for it.
        var opening: Task<VPNEndpoint, Error>?
        var endpoint: VPNEndpoint?
        var leases = 0
        var linger: Task<Void, Never>?
        /// The proxy as it was when the tunnel opened: a change reopens it.
        let proxy: ProxyServer
    }

    private var entries: [ProxyID: Entry] = [:]
    static let lingerSeconds: UInt64 = 30

    /// The tunnel for `proxy`, opened if it is not. Throws
    /// RemoteSessionError.vpn when it cannot be.
    func lease(_ proxy: ProxyServer, credentials: any CredentialRepository) async throws -> VPNLease {
        let id = proxy.id
        if var entry = entries[id], entry.proxy == proxy, !entry.tunnel.isClosed {
            entry.linger?.cancel()
            entry.linger = nil
            entry.leases += 1
            entries[id] = entry
            do {
                let endpoint = try await endpoint(of: entry)
                return makeLease(id: id, tunnel: entry.tunnel, endpoint: endpoint)
            } catch {
                drop(id, tunnel: entry.tunnel)
                throw mapped(error, proxy)
            }
        }
        if let old = entries.removeValue(forKey: id) { old.tunnel.stop() }

        let settings: VPNTunnelSettings
        do {
            settings = try Self.readSettings(proxy, credentials: credentials)
        } catch {
            throw mapped(error, proxy)
        }
        let tunnel = VPNTunnel(name: proxy.displayName, certificateHandler: nil)
        let opening = Task { try await tunnel.open(settings) }
        entries[id] = Entry(tunnel: tunnel, opening: opening, leases: 1, proxy: proxy)
        tunnel.onClose { [weak self] _ in
            Task { await self?.closed(id, tunnel: tunnel) }
        }
        do {
            let endpoint = try await opening.value
            if var entry = entries[id], entry.tunnel === tunnel {
                entry.endpoint = endpoint
                entry.opening = nil
                entries[id] = entry
            }
            return makeLease(id: id, tunnel: tunnel, endpoint: endpoint)
        } catch {
            drop(id, tunnel: tunnel)
            throw mapped(error, proxy)
        }
    }

    /// Opens the tunnel once and closes it: for "接続テスト" in Settings.
    /// `certificate` answers an unknown server certificate.
    func test(_ proxy: ProxyServer, credentials: any CredentialRepository,
              certificate: VPNTunnel.CertificateHandler?) async throws -> VPNEndpoint {
        let settings: VPNTunnelSettings
        do {
            settings = try Self.readSettings(proxy, credentials: credentials)
        } catch {
            throw mapped(error, proxy)
        }
        let tunnel = VPNTunnel(name: proxy.displayName, certificateHandler: certificate)
        defer { tunnel.stop() }
        do {
            return try await tunnel.open(settings)
        } catch {
            throw mapped(error, proxy)
        }
    }

    /// Closes the tunnel at once, say after the VPN was edited or deleted.
    func close(_ id: ProxyID) {
        entries.removeValue(forKey: id)?.tunnel.stop()
    }

    func statistics(_ id: ProxyID) -> (bytesIn: UInt64, bytesOut: UInt64, connections: UInt32)? {
        entries[id]?.tunnel.statistics()
    }

    // MARK: -

    private func endpoint(of entry: Entry) async throws -> VPNEndpoint {
        if let endpoint = entry.endpoint { return endpoint }
        if let opening = entry.opening { return try await opening.value }
        throw VPNFailure(kind: .connectionLost)
    }

    private func makeLease(id: ProxyID, tunnel: VPNTunnel, endpoint: VPNEndpoint) -> VPNLease {
        VPNLease(endpoint: endpoint, tunnel: tunnel) { [weak self] in
            Task { await self?.released(id, tunnel: tunnel) }
        }
    }

    private func released(_ id: ProxyID, tunnel: VPNTunnel) {
        guard var entry = entries[id], entry.tunnel === tunnel else { return }
        entry.leases = max(0, entry.leases - 1)
        if entry.leases == 0 {
            entry.linger?.cancel()
            entry.linger = Task { [weak self] in
                try? await Task.sleep(nanoseconds: Self.lingerSeconds * 1_000_000_000)
                guard !Task.isCancelled else { return }
                await self?.lingerEnded(id, tunnel: tunnel)
            }
        }
        entries[id] = entry
    }

    private func lingerEnded(_ id: ProxyID, tunnel: VPNTunnel) {
        guard let entry = entries[id], entry.tunnel === tunnel, entry.leases == 0 else { return }
        entries[id] = nil
        tunnel.stop()
    }

    private func drop(_ id: ProxyID, tunnel: VPNTunnel) {
        guard let entry = entries[id], entry.tunnel === tunnel else { return }
        entries[id] = nil
        entry.linger?.cancel()
        tunnel.stop()
    }

    /// The tunnel closed by itself: the next lease opens a new one. The
    /// sessions through it see their connections drop and reconnect.
    private func closed(_ id: ProxyID, tunnel: VPNTunnel) {
        guard let entry = entries[id], entry.tunnel === tunnel else { return }
        entry.linger?.cancel()
        entries[id] = nil
    }

    private static func readSettings(_ proxy: ProxyServer, credentials: any CredentialRepository) throws -> VPNTunnelSettings {
        guard let vpn = proxy.vpn else { throw VPNFailure(kind: .configuration, detail: "no VPN settings") }
        func secret(_ reference: CredentialReference?) throws -> String? {
            guard let reference else { return nil }
            return try credentials.password(for: reference)
        }
        let kind: VPNTunnelSettings.Kind
        switch proxy.kind {
        case .openVPN:
            guard let profile = try secret(vpn.profile), !profile.isEmpty else {
                throw VPNFailure(kind: .configuration, detail: "the .ovpn profile is not in the Keychain")
            }
            kind = .openVPN(profile: profile)
        case .softEther:
            kind = .softEther(host: proxy.host, port: proxy.port, hub: vpn.hub)
        case .socks5:
            throw VPNFailure(kind: .configuration, detail: "not a VPN")
        }
        return VPNTunnelSettings(
            kind: kind,
            username: vpn.usesPassword ? vpn.username : nil,
            password: vpn.usesPassword ? try secret(vpn.password) : nil,
            keyPassphrase: try secret(vpn.keyPassphrase),
            trustedCertificate: vpn.trustedCertificateSHA256.flatMap(Data.init(hexString:)))
    }

    private func mapped(_ error: Error, _ proxy: ProxyServer) -> RemoteSessionError {
        let failure = error as? VPNFailure ?? VPNFailure(kind: .configuration, detail: String(describing: error))
        return .vpn(name: proxy.displayName, failure: failure)
    }
}

extension Data {
    /// From 64 hex digits (or any even count); nil when malformed.
    init?(hexString: String) {
        let digits = Array(hexString.utf8)
        guard digits.count.isMultiple(of: 2) else { return nil }
        var bytes = [UInt8]()
        bytes.reserveCapacity(digits.count / 2)
        var index = 0
        while index < digits.count {
            guard let byte = UInt8(String(decoding: digits[index..<index + 2], as: UTF8.self), radix: 16) else { return nil }
            bytes.append(byte)
            index += 2
        }
        self.init(bytes)
    }

    var hexString: String { map { String(format: "%02x", $0) }.joined() }
}
