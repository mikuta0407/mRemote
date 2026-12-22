import XCTest
import AppleAdapters
import SSHProtocol
import SessionCore
@testable import mRemote

/// SSH sessions through the in-app VPN - VPNTunnelManager, VPNTunnel, the
/// mr_vpn engine and the SSH bridge's SOCKS5 sign-in - against the vpntest
/// VM (bridge/vpn/tests/README.md). Skipped unless it is given through
/// TEST_RUNNER_ variables:
///   MREMOTE_VPN_TEST_SOFTETHER_HOST  the VM's address (hub VPN, tester/vpntest1)
///   MREMOTE_VPN_TEST_OVPN            a path to tools/vpntest/a.ovpn
///   MREMOTE_VPN_TEST_SSH_USER/_PASSWORD  an account on the VM's sshd
final class VPNLiveTests: XCTestCase {
    private var sshUser = ""
    private var sshPassword = ""

    override func setUpWithError() throws {
        let environment = ProcessInfo.processInfo.environment
        guard let user = environment["MREMOTE_VPN_TEST_SSH_USER"],
              let password = environment["MREMOTE_VPN_TEST_SSH_PASSWORD"] else {
            throw XCTSkip("no vpntest VM (MREMOTE_VPN_TEST_*)")
        }
        sshUser = user
        sshPassword = password
    }

    private func sshSession(to host: String, through proxy: ProxyServer,
                            credentials: InMemoryCredentialRepository) -> SSHRemoteSession {
        var profile = ConnectionProfile(
            displayName: "vpn-live",
            endpoint: RemoteEndpoint(host: host, port: 22),
            account: RemoteAccount(username: sshUser),
            configuration: .ssh(SSHConfiguration(
                authentication: SSHAuthentication(keyID: nil, allowsKeyboardInteractive: true, allowsPassword: true),
                startupCommand: "echo through-vpn-$((40+2))")))
        profile.proxyID = proxy.id
        let configuration = EffectiveProfileResolver().resolve(
            profile: profile, globalSettings: .default, proxies: [proxy])
        return SSHRemoteSession(
            configuration: configuration, credentials: credentials,
            knownHosts: InMemoryKnownHostRepository(), keys: InMemorySSHKeyRepository())
    }

    /// Answers the host key and the password until connected, then waits
    /// for the startup command's output.
    private func run(_ session: SSHRemoteSession) async throws {
        try await session.connect()
        let deadline = Date().addingTimeInterval(60)
        var text = ""
        while Date() < deadline {
            let state = await session.state
            if state == .failed || state == .disconnected {
                XCTFail("ended: \(state); output: \(text)")
                return
            }
            if let challenge = await session.pendingChallenge {
                switch challenge {
                case .hostKey:
                    try await session.respond(to: challenge.id, with: .trustOnce)
                case .keyboardInteractive(let prompts):
                    try await session.respond(to: challenge.id, with: .keyboardInteractive(
                        answers: prompts.prompts.map { _ in sshPassword }))
                case .credential:
                    try await session.respond(to: challenge.id, with: .credential(
                        username: sshUser, domain: nil, password: sshPassword, save: false))
                default:
                    try await session.respond(to: challenge.id, with: .cancel)
                }
            }
            text += String(decoding: session.terminalOutput.drain(), as: UTF8.self)
            if text.contains("through-vpn-42") { break }
            try await Task.sleep(for: .milliseconds(50))
        }
        XCTAssertTrue(text.contains("through-vpn-42"), text)
        await session.disconnect(reason: .userRequested)
    }

    func testSoftEther() async throws {
        guard let host = ProcessInfo.processInfo.environment["MREMOTE_VPN_TEST_SOFTETHER_HOST"] else {
            throw XCTSkip("no SoftEther server")
        }
        let credentials = InMemoryCredentialRepository()
        let password = CredentialReference()
        try credentials.store(password: "vpntest1", for: password)
        var vpn = VPNConfiguration(usesPassword: true, username: "tester", password: password, hub: "VPN")
        // First the connection test, which asks about the certificate.
        let pin = PinBox()
        let endpoint = try await VPNTunnelManager.shared.test(
            name: "se", settings: VPNTunnelSettings(
                kind: .softEther(host: host, port: 443, hub: "VPN"), username: "tester", password: "vpntest1",
                keyPassphrase: nil, trustedCertificate: nil),
            certificate: { _, sha256 in
                pin.value = sha256.hexString
                return true
            })
        XCTAssertTrue(endpoint.address.hasPrefix("10.11.0."), endpoint.address)
        let fingerprint = try XCTUnwrap(pin.value)
        vpn.trustedCertificateSHA256 = fingerprint
        let proxy = ProxyServer(name: "se", kind: .softEther, host: host, port: 443, vpn: vpn)
        try await run(sshSession(to: "10.11.0.1", through: proxy, credentials: credentials))

        // A pin that does not match is refused, without asking.
        var wrong = proxy
        wrong.id = ProxyID()
        wrong.vpn?.trustedCertificateSHA256 = String(repeating: "00", count: 32)
        do {
            _ = try await VPNTunnelManager.shared.lease(wrong, credentials: credentials)
            XCTFail("a wrong pin was accepted")
        } catch RemoteSessionError.vpn(_, let failure) {
            XCTAssertEqual(failure.kind, .certificate)
        }
    }

    func testOpenVPN() async throws {
        guard let path = ProcessInfo.processInfo.environment["MREMOTE_VPN_TEST_OVPN"] else {
            throw XCTSkip("no .ovpn")
        }
        let text = try String(contentsOfFile: path, encoding: .utf8)
        let summary = try XCTUnwrap(OpenVPNProfileSummary(text))
        let credentials = InMemoryCredentialRepository()
        let profile = CredentialReference()
        try credentials.store(password: text, for: profile)
        let remote = try XCTUnwrap(summary.remotes.first)
        let proxy = ProxyServer(
            name: "ovpn", kind: .openVPN, host: remote.host, port: remote.port,
            vpn: VPNConfiguration(profile: profile, profileName: "a.ovpn"))
        // The second session reuses the lingering tunnel, and its name is
        // looked up by the VPN's DNS.
        try await run(sshSession(to: "10.8.0.1", through: proxy, credentials: credentials))
        try await run(sshSession(to: "vpntest.vpn", through: proxy, credentials: credentials))
        let statistics = await VPNTunnelManager.shared.statistics(proxy.id)
        XCTAssertNotNil(statistics, "the tunnel lingers after its sessions")
        await VPNTunnelManager.shared.close(proxy.id)
    }
}

private final class PinBox: @unchecked Sendable {
    var value: String?
}
