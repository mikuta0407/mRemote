import SessionCore
import XCTest

final class OpenVPNProfileSummaryTests: XCTestCase {
    func testRemotesTakeTheDefaults() throws {
        let summary = try XCTUnwrap(OpenVPNProfileSummary("""
        client
        dev tun
        proto tcp-client
        port 443
        remote vpn.example.com
        remote 192.0.2.1 1195 udp
        auth-user-pass
        <ca>
        -----BEGIN CERTIFICATE-----
        remote not.a.remote 1
        -----END CERTIFICATE-----
        </ca>
        """))
        XCTAssertEqual(summary.remotes.count, 2)
        XCTAssertEqual(summary.remotes[0], .init(host: "vpn.example.com", port: 443, proto: "tcp"))
        XCTAssertEqual(summary.remotes[1], .init(host: "192.0.2.1", port: 1195, proto: "udp"))
        XCTAssertTrue(summary.usesPassword)
        XCTAssertFalse(summary.hasClientCertificate)
        XCTAssertEqual(summary.firstRemoteDescription, "vpn.example.com:443 (TCP)")
    }

    func testAnEncryptedKeyAsksForItsPassphrase() throws {
        let summary = try XCTUnwrap(OpenVPNProfileSummary("""
        client
        remote h 1194
        <cert>
        x
        </cert>
        <key>
        -----BEGIN ENCRYPTED PRIVATE KEY-----
        -----END ENCRYPTED PRIVATE KEY-----
        </key>
        """))
        XCTAssertTrue(summary.hasEncryptedKey)
        XCTAssertTrue(summary.hasClientCertificate)
        XCTAssertFalse(summary.usesPassword)
    }

    func testNotAProfile() {
        XCTAssertNil(OpenVPNProfileSummary("hello world"))
        XCTAssertNil(OpenVPNProfileSummary("client\ndev tun\n"))
    }
}
