import XCTest
import AppleAdapters
import SessionCore

/// docs/data-and-security.md 2.4: passwords and SSH keys move between this
/// device's keychain and iCloud Keychain with the user's switch, and are
/// never lost on the way. In the Simulator's keychain, under services of
/// the tests' own.
final class KeychainSyncTests: XCTestCase {
    private final class Switch: @unchecked Sendable {
        var on = false
    }

    private let service = "net.mikuta0407.mRemote.tests.sync.\(UUID().uuidString)"

    func testAPasswordMovesBothWaysAndStaysReadable() throws {
        let toggle = Switch()
        let repository = KeychainCredentialRepository(service: service, sync: KeychainSyncSetting { toggle.on })
        let reference = CredentialReference()
        defer { try? repository.delete(reference) }

        try repository.store(password: "local", for: reference)
        XCTAssertEqual(try repository.password(for: reference), "local")

        toggle.on = true
        try repository.applySyncSetting()
        XCTAssertEqual(try repository.password(for: reference), "local", "moved to iCloud Keychain")
        XCTAssertFalse(try hasItem(account: reference.rawValue.uuidString, synchronized: false), "no local copy left")
        XCTAssertTrue(try hasItem(account: reference.rawValue.uuidString, synchronized: true))

        try repository.store(password: "changed", for: reference)
        XCTAssertEqual(try repository.password(for: reference), "changed")

        toggle.on = false
        try repository.applySyncSetting()
        XCTAssertEqual(try repository.password(for: reference), "changed", "copied back to the device")
        XCTAssertTrue(try hasItem(account: reference.rawValue.uuidString, synchronized: false))
        XCTAssertTrue(try hasItem(account: reference.rawValue.uuidString, synchronized: true),
                      "left in iCloud for the other devices")

        try repository.delete(reference)
        XCTAssertNil(try repository.password(for: reference))
        XCTAssertFalse(try hasItem(account: reference.rawValue.uuidString, synchronized: true), "deleted everywhere")
    }

    func testSSHKeysAreListedOnceWhicheverKindTheyAreIn() throws {
        let toggle = Switch()
        let repository = KeychainSSHKeyRepository(service: service, sync: KeychainSyncSetting { toggle.on })
        let metadata = SSHKeyMetadata(name: "k", keyType: "ssh-ed25519", publicKey: "ssh-ed25519 AAAA k",
                                      fingerprint: "SHA256:x", isEncrypted: true)
        defer { try? repository.delete(metadata.id) }
        try repository.store(metadata, privateKey: Data("private".utf8))
        try repository.storePassphrase("secret", for: metadata.id)

        toggle.on = true
        try repository.applySyncSetting()
        XCTAssertEqual(try repository.allKeys().map(\.id), [metadata.id])
        XCTAssertEqual(try repository.privateKey(for: metadata.id), Data("private".utf8))
        XCTAssertEqual(try repository.passphrase(for: metadata.id), "secret")

        toggle.on = false
        try repository.applySyncSetting()
        XCTAssertEqual(try repository.allKeys().map(\.id), [metadata.id], "one key, not one per copy")
    }

    private func hasItem(account: String, synchronized: Bool) throws -> Bool {
        let query: [String: Any] = [
            kSecClass as String: kSecClassGenericPassword,
            kSecAttrService as String: service,
            kSecAttrAccount as String: account,
            kSecAttrSynchronizable as String: synchronized,
        ]
        let status = SecItemCopyMatching(query as CFDictionary, nil)
        if status == errSecItemNotFound { return false }
        guard status == errSecSuccess else { throw NSError(domain: NSOSStatusErrorDomain, code: Int(status)) }
        return true
    }
}
