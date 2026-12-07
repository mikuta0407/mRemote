import Foundation

/// What a Mac's Screen Sharing has shown of itself before
/// (docs/screen-sharing-design.md 5): that it proved it holds the account's
/// password (Apple's SRP login), and that its sessions were encrypted. A
/// later connection that offers less is refused before any password is sent:
/// that is what something impersonating the Mac, or stripping the
/// encryption on the way, would look like.
public struct MacIdentityRecord: Hashable, Sendable, Codable {
    public var host: String
    public var port: UInt16
    public var provedIdentity: Bool
    public var encrypted: Bool
    public var since: Date

    public init(host: String, port: UInt16, provedIdentity: Bool, encrypted: Bool, since: Date = Date()) {
        self.host = host
        self.port = port
        self.provedIdentity = provedIdentity
        self.encrypted = encrypted
        self.since = since
    }

    public var key: String { "\(host.lowercased()):\(port)" }
}

public protocol MacIdentityStore: Sendable {
    func record(host: String, port: UInt16) -> MacIdentityRecord?
    /// Keeps the strongest of what was seen: a Mac that proved itself once
    /// stays expected to.
    func remember(_ record: MacIdentityRecord)
    func forget(host: String, port: UInt16)
    func allRecords() -> [MacIdentityRecord]
}

extension MacIdentityStore {
    public func remember(_ record: MacIdentityRecord) {}
}

/// On this device, in the user defaults: not secret, and a Mac the user
/// connects to from another device proves itself there.
public final class UserDefaultsMacIdentityStore: MacIdentityStore, @unchecked Sendable {
    private let defaults: UserDefaults
    private let key: String
    private let lock = NSLock()

    public init(defaults: UserDefaults = .standard, key: String = "screenSharingIdentities") {
        self.defaults = defaults
        self.key = key
    }

    private func load() -> [String: MacIdentityRecord] {
        guard let data = defaults.data(forKey: key) else { return [:] }
        return (try? JSONDecoder().decode([String: MacIdentityRecord].self, from: data)) ?? [:]
    }

    private func save(_ records: [String: MacIdentityRecord]) {
        defaults.set(try? JSONEncoder().encode(records), forKey: key)
    }

    public func record(host: String, port: UInt16) -> MacIdentityRecord? {
        lock.withLock { load()[MacIdentityRecord(host: host, port: port, provedIdentity: false, encrypted: false).key] }
    }

    public func remember(_ record: MacIdentityRecord) {
        lock.withLock {
            var records = load()
            var merged = record
            if let old = records[record.key] {
                merged.provedIdentity = old.provedIdentity || record.provedIdentity
                merged.encrypted = old.encrypted || record.encrypted
                merged.since = old.since
            }
            records[record.key] = merged
            save(records)
        }
    }

    public func forget(host: String, port: UInt16) {
        lock.withLock {
            var records = load()
            records[MacIdentityRecord(host: host, port: port, provedIdentity: false, encrypted: false).key] = nil
            save(records)
        }
    }

    public func allRecords() -> [MacIdentityRecord] {
        lock.withLock { load().values.sorted { $0.key < $1.key } }
    }
}
