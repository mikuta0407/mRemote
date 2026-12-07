import Foundation
import Security

/// Data items under one Keychain service, one per account name - the shape
/// the SSH stores share. The data protection keychain on iOS, and the login
/// keychain on the ad-hoc signed Mac build (`KeychainStore`), where items
/// cannot be listed, so an index item keeps the account names.
struct KeychainDataStore: Sendable {
    enum Accessibility: Sendable {
        case afterFirstUnlock
        case whenUnlocked

        var attribute: CFString {
            switch self {
            case .afterFirstUnlock: return kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly
            case .whenUnlocked: return kSecAttrAccessibleWhenUnlockedThisDeviceOnly
            }
        }

        /// The same, for an item synced through iCloud Keychain.
        var syncedAttribute: CFString {
            switch self {
            case .afterFirstUnlock: return kSecAttrAccessibleAfterFirstUnlock
            case .whenUnlocked: return kSecAttrAccessibleWhenUnlocked
            }
        }
    }

    let service: String
    let store: KeychainStore
    private let items: SyncableKeychainItems

    private static let indexAccount = "_index"

    init(service: String, accessGroup: String?, store: KeychainStore, accessible: Accessibility,
         sync: KeychainSyncSetting = .off) {
        self.service = service
        self.store = store
        items = SyncableKeychainItems(
            service: service, accessGroup: accessGroup, store: store,
            localAccessible: accessible.attribute, syncedAccessible: accessible.syncedAttribute, sync: sync)
    }

    private var login: LoginKeychain? {
        store == .login ? LoginKeychain(service: service) : nil
    }

    func read(account: String) throws -> Data? {
        if let login { return try login.read(account: account) }
        return try items.read(account: account)
    }

    func write(_ data: Data, account: String) throws {
        if let login {
            try login.write(data, account: account)
            try updateIndex(login) { if !$0.contains(account) { $0.append(account) } }
            return
        }
        try items.write(data, account: account)
    }

    func delete(account: String) throws {
        if let login {
            try login.delete(account: account)
            try updateIndex(login) { $0.removeAll { $0 == account } }
            return
        }
        try items.delete(account: account)
    }

    func accounts() throws -> [String] {
        if let login { return try index(login) }
        return try items.accounts()
    }

    /// See `SyncableKeychainItems.moveAllToPreferredKind`.
    func applySyncSetting() throws {
        guard login == nil else { return }
        try items.moveAllToPreferredKind()
    }

    private func index(_ login: LoginKeychain) throws -> [String] {
        guard let data = try login.read(account: Self.indexAccount) else { return [] }
        return (try? JSONDecoder().decode([String].self, from: data)) ?? []
    }

    private func updateIndex(_ login: LoginKeychain, _ change: (inout [String]) -> Void) throws {
        let before = try index(login)
        var after = before
        change(&after)
        guard after != before else { return }
        if after.isEmpty { return try login.delete(account: Self.indexAccount) }
        try login.write(try JSONEncoder().encode(after), account: Self.indexAccount)
    }
}
