import Foundation
import Security

/// Whether a kind of secret goes to iCloud Keychain, read at each write so
/// the setting takes effect at once. The user turns it on (docs/
/// data-and-security.md section 2.4); off is the default.
public struct KeychainSyncSetting: Sendable {
    private let read: @Sendable () -> Bool

    public init(_ read: @escaping @Sendable () -> Bool) { self.read = read }

    public static let off = KeychainSyncSetting { false }

    /// A Boolean in the standard user defaults.
    public static func userDefault(_ key: String) -> KeychainSyncSetting {
        KeychainSyncSetting { UserDefaults.standard.bool(forKey: key) }
    }

    public var isOn: Bool { read() }
}

/// Generic-password items of one service in the data protection keychain,
/// each either on this device only or synchronised through iCloud Keychain.
///
/// A read takes the copy the setting prefers and falls back to the other,
/// so turning sync on or off never loses an item. A write goes to the
/// preferred kind; on, it removes the local copy. Off, it leaves the synced
/// one: deleting it would delete it on the user's other devices too.
struct SyncableKeychainItems: Sendable {
    let service: String
    let accessGroup: String?
    let store: KeychainStore
    /// For the local copy (a `ThisDeviceOnly` class) and the synced one;
    /// kept as strings, which CFString is not Sendable to be.
    let localAccessible: String
    let syncedAccessible: String
    let sync: KeychainSyncSetting

    init(service: String, accessGroup: String?, store: KeychainStore,
         localAccessible: CFString, syncedAccessible: CFString, sync: KeychainSyncSetting) {
        self.service = service
        self.accessGroup = accessGroup
        self.store = store
        self.localAccessible = localAccessible as String
        self.syncedAccessible = syncedAccessible as String
        self.sync = sync
    }

    private func query(account: String?, synchronizable: Any) -> [String: Any] {
        var query: [String: Any] = [
            kSecClass as String: kSecClassGenericPassword,
            kSecAttrService as String: service,
            kSecAttrSynchronizable as String: synchronizable,
        ]
        if let account { query[kSecAttrAccount as String] = account }
        if let accessGroup { query[kSecAttrAccessGroup as String] = accessGroup }
        store.apply(to: &query)
        return query
    }

    private func read(account: String, synchronized: Bool) throws -> Data? {
        var query = query(account: account, synchronizable: synchronized)
        query[kSecReturnData as String] = true
        query[kSecMatchLimit as String] = kSecMatchLimitOne
        var item: CFTypeRef?
        let status = SecItemCopyMatching(query as CFDictionary, &item)
        if status == errSecItemNotFound { return nil }
        guard status == errSecSuccess else {
            throw KeychainError(operation: "SecItemCopyMatching", status: status)
        }
        return item as? Data
    }

    private func write(_ data: Data, account: String, synchronized: Bool) throws {
        let query = query(account: account, synchronizable: synchronized)
        let attributes: [String: Any] = [
            kSecValueData as String: data,
            kSecAttrAccessible as String: synchronized ? syncedAccessible : localAccessible,
        ]
        let updateStatus = SecItemUpdate(query as CFDictionary, attributes as CFDictionary)
        if updateStatus == errSecSuccess { return }
        guard updateStatus == errSecItemNotFound else {
            throw KeychainError(operation: "SecItemUpdate", status: updateStatus)
        }
        var insert = query
        insert.merge(attributes) { _, new in new }
        let addStatus = SecItemAdd(insert as CFDictionary, nil)
        guard addStatus == errSecSuccess else {
            throw KeychainError(operation: "SecItemAdd", status: addStatus)
        }
    }

    private func delete(account: String?, synchronizable: Any) throws {
        let status = SecItemDelete(query(account: account, synchronizable: synchronizable) as CFDictionary)
        guard status == errSecSuccess || status == errSecItemNotFound else {
            throw KeychainError(operation: "SecItemDelete", status: status)
        }
    }

    func read(account: String) throws -> Data? {
        let preferred = sync.isOn
        return try read(account: account, synchronized: preferred) ?? read(account: account, synchronized: !preferred)
    }

    func write(_ data: Data, account: String) throws {
        if sync.isOn {
            try write(data, account: account, synchronized: true)
            try delete(account: account, synchronizable: false)
        } else {
            try write(data, account: account, synchronized: false)
        }
    }

    /// Both copies: deleting a secret here deletes it everywhere.
    func delete(account: String) throws {
        try delete(account: account, synchronizable: kSecAttrSynchronizableAny)
    }

    func accounts() throws -> [String] {
        var query = query(account: nil, synchronizable: kSecAttrSynchronizableAny)
        query[kSecReturnAttributes as String] = true
        query[kSecMatchLimit as String] = kSecMatchLimitAll
        var items: CFTypeRef?
        let status = SecItemCopyMatching(query as CFDictionary, &items)
        if status == errSecItemNotFound { return [] }
        guard status == errSecSuccess else {
            throw KeychainError(operation: "SecItemCopyMatching", status: status)
        }
        let names = ((items as? [[String: Any]]) ?? []).compactMap { $0[kSecAttrAccount as String] as? String }
        var seen = Set<String>()
        return names.filter { seen.insert($0).inserted }
    }

    /// After the setting changed: every item moved to the kind it now
    /// prefers. On, a local copy goes to iCloud Keychain unless one is
    /// already there (from another device), and the local one is removed.
    /// Off, the synced ones are copied to this device and stay in iCloud for
    /// the other devices.
    func moveAllToPreferredKind() throws {
        let toSynced = sync.isOn
        for account in try accounts() {
            guard let data = try read(account: account, synchronized: !toSynced) else { continue }
            if try read(account: account, synchronized: toSynced) == nil {
                try write(data, account: account, synchronized: toSynced)
            }
            if toSynced { try delete(account: account, synchronizable: false) }
        }
    }
}
