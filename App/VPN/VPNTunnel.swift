import Foundation
import SessionCore
import os

private let vpnLog = Logger(subsystem: "net.mikuta0407.mRemote", category: "vpn")

/// Where a session connects to use an open tunnel: its SOCKS5 server on
/// loopback, with the random sign-in the engine made for it.
struct VPNEndpoint: Sendable, Hashable {
    let port: UInt16
    let username: String
    let password: String
    /// For show: "10.8.0.6/24", the DNS servers, the cipher.
    let address: String
    let dnsServers: String
    let cipher: String
}

/// What opening a tunnel needs: the saved proxy with its secrets read.
struct VPNTunnelSettings: Sendable {
    enum Kind: Sendable {
        case openVPN(profile: String)
        case softEther(host: String, port: UInt16, hub: String)
    }

    let kind: Kind
    let username: String?
    let password: String?
    let keyPassphrase: String?
    /// SoftEther: the accepted certificate (32 bytes).
    let trustedCertificate: Data?
}

/// One mr_vpn tunnel. The engine calls back on its own thread; this class
/// turns that into `open()` and `closed`, and owns the native handle.
final class VPNTunnel: @unchecked Sendable {
    /// A certificate the tunnel asks about; answer true to go on.
    typealias CertificateHandler = @Sendable (_ der: Data, _ sha256: Data) async -> Bool

    private let lock = NSLock()
    private var handle: OpaquePointer?
    private var endpoint: VPNEndpoint?
    private var failure: VPNFailure?
    private var readyWaiters: [CheckedContinuation<VPNEndpoint, Error>] = []
    private var closeHandlers: [@Sendable (VPNFailure) -> Void] = []
    private let certificateHandler: CertificateHandler?
    private let name: String

    init(name: String, certificateHandler: CertificateHandler?) {
        self.name = name
        self.certificateHandler = certificateHandler
    }

    deinit {
        if let handle { mr_vpn_tunnel_destroy(handle) }
    }

    /// Starts the tunnel and waits until it carries traffic.
    func open(_ settings: VPNTunnelSettings) async throws -> VPNEndpoint {
        try start(settings)
        return try await withCheckedThrowingContinuation { continuation in
            lock.lock()
            if let endpoint {
                lock.unlock()
                continuation.resume(returning: endpoint)
            } else if let failure {
                lock.unlock()
                continuation.resume(throwing: failure)
            } else {
                readyWaiters.append(continuation)
                lock.unlock()
            }
        }
    }

    /// Called once when the tunnel closes, at once if it already has.
    func onClose(_ handler: @escaping @Sendable (VPNFailure) -> Void) {
        lock.lock()
        if let failure {
            lock.unlock()
            handler(failure)
            return
        }
        closeHandlers.append(handler)
        lock.unlock()
    }

    var isClosed: Bool { closedFailure != nil }

    var closedFailure: VPNFailure? {
        lock.lock()
        defer { lock.unlock() }
        return failure
    }

    func statistics() -> (bytesIn: UInt64, bytesOut: UInt64, connections: UInt32)? {
        lock.lock()
        let handle = handle
        lock.unlock()
        guard let handle else { return nil }
        var statistics = mr_vpn_statistics()
        guard mr_vpn_tunnel_statistics(handle, &statistics) == MR_VPN_OK else { return nil }
        return (statistics.bytes_in, statistics.bytes_out, statistics.connections)
    }

    func stop() {
        lock.lock()
        let handle = handle
        lock.unlock()
        if let handle { mr_vpn_tunnel_stop(handle) }
    }

    // MARK: - Native

    private func start(_ settings: VPNTunnelSettings) throws {
        var config = mr_vpn_config()
        config.abi_version = MR_VPN_ABI_VERSION
        var strings: [UnsafeMutablePointer<CChar>] = []
        defer {
            // create copied them; wipe ours.
            for pointer in strings {
                memset_s(pointer, strlen(pointer), 0, strlen(pointer))
                free(pointer)
            }
        }
        func c(_ text: String) -> UnsafePointer<CChar> {
            let pointer = strdup(text)!
            strings.append(pointer)
            return UnsafePointer(pointer)
        }
        switch settings.kind {
        case .openVPN(let profile):
            config.kind = MR_VPN_KIND_OPENVPN
            config.openvpn_config = c(profile)
            config.openvpn_config_length = profile.utf8.count
        case .softEther(let host, let port, let hub):
            config.kind = MR_VPN_KIND_SOFTETHER
            config.host = c(host)
            config.port = port
            config.hub = c(hub)
        }
        if let username = settings.username, !username.isEmpty {
            config.username = c(username)
            config.username_length = username.utf8.count
            let password = settings.password ?? ""
            config.password = c(password)
            config.password_length = password.utf8.count
        }
        if let passphrase = settings.keyPassphrase, !passphrase.isEmpty {
            config.private_key_password = c(passphrase)
            config.private_key_password_length = passphrase.utf8.count
        }
        var callbacks = mr_vpn_callbacks(
            context: Unmanaged.passUnretained(self).toOpaque(),
            on_state: vpnOnState,
            on_ready: vpnOnReady,
            on_certificate: vpnOnCertificate,
            on_log: vpnOnLog)
        var created: OpaquePointer?
        let status: mr_vpn_status
        if let pin = settings.trustedCertificate, pin.count == 32 {
            status = pin.withUnsafeBytes { bytes in
                config.trusted_certificate_sha256 = bytes.bindMemory(to: UInt8.self).baseAddress
                return mr_vpn_tunnel_create(&config, &callbacks, &created)
            }
        } else {
            status = mr_vpn_tunnel_create(&config, &callbacks, &created)
        }
        guard status == MR_VPN_OK, let created else {
            throw VPNFailure(kind: .configuration, detail: "create: \(status.rawValue)")
        }
        lock.lock()
        handle = created
        lock.unlock()
        guard mr_vpn_tunnel_start(created) == MR_VPN_OK else {
            throw VPNFailure(kind: .configuration, detail: "start")
        }
    }

    fileprivate func stateChanged(_ state: mr_vpn_state, failure kind: mr_vpn_failure, detail: String) {
        guard state == MR_VPN_STATE_CLOSED else { return }
        let failure = VPNFailure(kind: VPNFailure.Kind(rawValue: Int(kind.rawValue)) ?? .protocolError, detail: detail)
        vpnLog.info("\(self.name, privacy: .private) closed: \(failure.kind.rawValue) \(detail, privacy: .public)")
        lock.lock()
        self.failure = failure
        let waiters = readyWaiters
        let handlers = closeHandlers
        readyWaiters = []
        closeHandlers = []
        lock.unlock()
        waiters.forEach { $0.resume(throwing: failure) }
        handlers.forEach { $0(failure) }
    }

    fileprivate func ready(_ ready: VPNEndpoint) {
        vpnLog.info("ready \(ready.address, privacy: .private) \(ready.cipher, privacy: .public)")
        lock.lock()
        endpoint = ready
        let waiters = readyWaiters
        readyWaiters = []
        lock.unlock()
        waiters.forEach { $0.resume(returning: ready) }
    }

    fileprivate func askCertificate(id: UInt64, der: Data, sha256: Data) {
        guard let certificateHandler else {
            answer(id, accept: false)
            return
        }
        Task {
            let accepted = await certificateHandler(der, sha256)
            self.answer(id, accept: accepted)
        }
    }

    private func answer(_ id: UInt64, accept: Bool) {
        lock.lock()
        let handle = handle
        lock.unlock()
        if let handle { _ = mr_vpn_tunnel_respond_certificate(handle, id, accept ? 1 : 0) }
    }
}

private func tunnel(_ context: UnsafeMutableRawPointer?) -> VPNTunnel? {
    context.map { Unmanaged<VPNTunnel>.fromOpaque($0).takeUnretainedValue() }
}

private func vpnOnState(_ context: UnsafeMutableRawPointer?, _ state: mr_vpn_state, _ failure: mr_vpn_failure,
                        _ detail: UnsafePointer<CChar>?) {
    tunnel(context)?.stateChanged(state, failure: failure, detail: detail.map { String(cString: $0) } ?? "")
}

private func vpnOnReady(_ context: UnsafeMutableRawPointer?, _ ready: UnsafePointer<mr_vpn_ready>?) {
    guard let ready = ready?.pointee else { return }
    func text(_ pointer: UnsafePointer<CChar>?) -> String { pointer.map { String(cString: $0) } ?? "" }
    tunnel(context)?.ready(VPNEndpoint(
        port: ready.socks_port, username: text(ready.socks_username), password: text(ready.socks_password),
        address: text(ready.address), dnsServers: text(ready.dns_servers), cipher: text(ready.cipher)))
}

private func vpnOnCertificate(_ context: UnsafeMutableRawPointer?, _ id: UInt64, _ der: UnsafePointer<UInt8>?,
                              _ length: Int, _ sha256: UnsafePointer<UInt8>?) {
    let certificate = der.map { Data(bytes: $0, count: length) } ?? Data()
    let digest = sha256.map { Data(bytes: $0, count: 32) } ?? Data()
    tunnel(context)?.askCertificate(id: id, der: certificate, sha256: digest)
}

private func vpnOnLog(_ context: UnsafeMutableRawPointer?, _ line: UnsafePointer<CChar>?) {
    guard let line else { return }
    vpnLog.debug("\(String(cString: line), privacy: .private)")
}
