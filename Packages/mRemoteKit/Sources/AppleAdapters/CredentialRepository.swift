import Foundation
import Security
import SessionCore

/// Stores connection passwords. Nothing else in the app may hold one for
/// longer than a connect attempt needs it.
public protocol CredentialRepository: Sendable {
    func password(for reference: CredentialReference) throws -> String?
    func store(password: String, for reference: CredentialReference) throws
    func delete(_ reference: CredentialReference) throws
    /// After the iCloud Keychain setting changed: moves the stored passwords
    /// to the kind it now prefers.
    func applySyncSetting() throws
}

extension CredentialRepository {
    public func applySyncSetting() throws {}
}

public struct KeychainError: Error, Hashable, Sendable, CustomStringConvertible {
    public let operation: String
    public let status: OSStatus

    public var description: String { "\(operation) failed with OSStatus \(status)" }
}

/// A Keychain generic password per credential.
///
/// The account name is the credential UUID, never the host: a guessable
/// account name would let another item on the same access group be
/// correlated with a specific server. Items are `ThisDeviceOnly` and stay
/// on the device, unless the user has them synced through iCloud Keychain
/// (`sync`; not with the login keychain).
public struct KeychainCredentialRepository: CredentialRepository {
    private let service: String
    private let store: KeychainStore
    private let items: SyncableKeychainItems

    public init(
        service: String = "net.mikuta0407.mRemote.credentials",
        accessGroup: String? = nil,
        store: KeychainStore = .dataProtection,
        sync: KeychainSyncSetting = .off
    ) {
        self.service = service
        self.store = store
        items = SyncableKeychainItems(
            service: service, accessGroup: accessGroup, store: store,
            localAccessible: kSecAttrAccessibleWhenUnlockedThisDeviceOnly,
            syncedAccessible: kSecAttrAccessibleWhenUnlocked, sync: sync)
    }

    private var login: LoginKeychain? {
        store == .login ? LoginKeychain(service: service) : nil
    }

    public func password(for reference: CredentialReference) throws -> String? {
        if let login {
            return try login.read(account: reference.rawValue.uuidString).flatMap { String(data: $0, encoding: .utf8) }
        }
        return try items.read(account: reference.rawValue.uuidString).flatMap { String(data: $0, encoding: .utf8) }
    }

    public func store(password: String, for reference: CredentialReference) throws {
        guard let data = password.data(using: .utf8) else {
            throw KeychainError(operation: "encode password", status: errSecParam)
        }
        if let login {
            return try login.write(data, account: reference.rawValue.uuidString)
        }
        try items.write(data, account: reference.rawValue.uuidString)
    }

    public func delete(_ reference: CredentialReference) throws {
        if let login {
            return try login.delete(account: reference.rawValue.uuidString)
        }
        try items.delete(account: reference.rawValue.uuidString)
    }

    public func applySyncSetting() throws {
        guard login == nil else { return }
        try items.moveAllToPreferredKind()
    }
}

/// For tests and previews. Deliberately not a fallback the app can select at
/// runtime: a misconfigured build must fail to reach the Keychain rather than
/// quietly keep passwords in memory.
public final class InMemoryCredentialRepository: CredentialRepository, @unchecked Sendable {
    private let lock = NSLock()
    private var storage: [CredentialReference: String] = [:]

    public init() {}

    public func password(for reference: CredentialReference) throws -> String? {
        lock.withLock { storage[reference] }
    }

    public func store(password: String, for reference: CredentialReference) throws {
        lock.withLock { storage[reference] = password }
    }

    public func delete(_ reference: CredentialReference) throws {
        _ = lock.withLock { storage.removeValue(forKey: reference) }
    }
}
