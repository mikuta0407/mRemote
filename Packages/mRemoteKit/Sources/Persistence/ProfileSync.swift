import CryptoKit
import Foundation
import SessionCore

/// iCloud sync of the connection list (docs/data-and-security.md section
/// 2.4): each profile and each proxy is one entry in a key-value store
/// shared by the user's devices, the newest write winning. A deletion is
/// an entry too (a tombstone), so a device that was away learns of it.
///
/// This is the decision of what to change on each side; the store itself
/// (NSUbiquitousKeyValueStore) and the timing live in the app.
public enum ProfileSync {
    /// Keys: "p.<uuid>" a profile, "x.<uuid>" a proxy. Nothing else in the
    /// store is ours.
    public static let profilePrefix = "p."
    public static let proxyPrefix = "x."

    public static func isSyncKey(_ key: String) -> Bool {
        key.hasPrefix(profilePrefix) || key.hasPrefix(proxyPrefix)
    }

    /// One entry. `schema` is the store version of the app that wrote it: an
    /// older app leaves a newer entry alone rather than write back a profile
    /// without the fields it does not know.
    public struct Envelope: Codable, Hashable, Sendable {
        public var schema: Int
        public var modifiedAt: Date
        public var deleted: Bool
        public var profile: ConnectionProfile?
        public var proxy: ProxyServer?

        public init(schema: Int = SchemaVersion.current.rawValue, modifiedAt: Date, deleted: Bool = false,
                    profile: ConnectionProfile? = nil, proxy: ProxyServer? = nil) {
            self.schema = schema
            self.modifiedAt = modifiedAt
            self.deleted = deleted
            self.profile = profile
            self.proxy = proxy
        }
    }

    /// What this device last agreed with the store on, per key: kept on the
    /// device, so a local change is told from a remote one.
    public struct RecordState: Codable, Hashable, Sendable {
        /// Of the synced content; empty for a deletion.
        public var hash: String
        public var modifiedAt: Date
        public var deleted: Bool

        public init(hash: String, modifiedAt: Date, deleted: Bool) {
            self.hash = hash
            self.modifiedAt = modifiedAt
            self.deleted = deleted
        }
    }

    public struct Plan: Sendable {
        /// To put into the local list. A profile keeps its local
        /// `lastConnectedAt`, which is not synced.
        public var profileUpserts: [ConnectionProfile] = []
        public var profileDeletions: [ProfileID] = []
        public var proxyUpserts: [ProxyServer] = []
        public var proxyDeletions: [ProxyID] = []
        /// To write to the store.
        public var writes: [String: Data] = [:]
        public var state: [String: RecordState] = [:]
        /// Entries from a newer app, left alone.
        public var newerEntries = 0

        public var changesLocal: Bool {
            !profileUpserts.isEmpty || !profileDeletions.isEmpty || !proxyUpserts.isEmpty || !proxyDeletions.isEmpty
        }
    }

    private struct LocalItem {
        var hash: String
        /// When it last changed here, as far as is known: a profile's
        /// `updatedAt`; nil when unknown (a proxy), which loses to the store.
        var changedAt: Date?
        var profile: ConnectionProfile?
        var proxy: ProxyServer?
    }

    /// Pulls what changed in the store, then pushes what changed here.
    /// `state` is from the last call (empty on the first, which merges the
    /// two lists: the newer of each pair wins, and what only one side has is
    /// kept).
    public static func plan(
        local: ProfileDocument, remote: [String: Data], state: [String: RecordState], now: Date = Date()
    ) -> Plan {
        var plan = Plan()
        plan.state = state
        // Whole seconds, as the entries' dates are written: a time kept here
        // must equal the one read back.
        let now = Date(timeIntervalSince1970: now.timeIntervalSince1970.rounded(.down))

        var locals: [String: LocalItem] = [:]
        for profile in local.profiles {
            let synced = syncedForm(profile)
            locals[profilePrefix + profile.id.rawValue.uuidString] = LocalItem(
                hash: hash(synced), changedAt: profile.updatedAt, profile: synced)
        }
        for proxy in local.proxies {
            locals[proxyPrefix + proxy.id.rawValue.uuidString] = LocalItem(hash: hash(proxy), changedAt: nil, proxy: proxy)
        }

        var remotes: [String: Envelope] = [:]
        var skipped: Set<String> = []
        let decoder = makeDecoder()
        for (key, data) in remote where isSyncKey(key) {
            guard let envelope = try? decoder.decode(Envelope.self, from: data),
                  envelope.schema <= SchemaVersion.current.rawValue,
                  envelope.deleted || (key.hasPrefix(profilePrefix) ? envelope.profile != nil : envelope.proxy != nil)
            else {
                skipped.insert(key)
                continue
            }
            remotes[key] = envelope
        }
        plan.newerEntries = skipped.count

        let keys = Set(locals.keys).union(remotes.keys).union(state.keys).subtracting(skipped)
        for key in keys.sorted() {
            let item = locals[key]
            let envelope = remotes[key]
            let known = state[key]

            let remoteChanged = envelope.map { known == nil || $0.modifiedAt != known!.modifiedAt } ?? false
            let localChanged: Bool
            if let known {
                localChanged = item.map { $0.hash != known.hash || known.deleted } ?? !known.deleted
            } else {
                localChanged = item != nil
            }

            var takeRemote = remoteChanged
            if remoteChanged && localChanged, let envelope {
                // Both sides changed: the later one. A change here of unknown
                // time (a deletion, a proxy) yields to the store, which keeps
                // the data.
                let localTime = item?.changedAt ?? .distantPast
                takeRemote = envelope.modifiedAt >= localTime
            }

            if takeRemote, let envelope {
                apply(envelope, key: key, hadLocal: item != nil, to: &plan)
            } else if localChanged {
                let schema = item?.profile.map { SchemaVersion.required(for: $0) }
                    ?? item?.proxy.map { SchemaVersion.required(for: $0) } ?? .v5
                let pushed = Envelope(schema: schema.rawValue, modifiedAt: now, deleted: item == nil,
                                      profile: item?.profile, proxy: item?.proxy)
                if let data = try? makeEncoder().encode(pushed) {
                    plan.writes[key] = data
                    plan.state[key] = RecordState(hash: item?.hash ?? "", modifiedAt: now, deleted: item == nil)
                }
            }
        }
        return plan
    }

    private static func apply(_ envelope: Envelope, key: String, hadLocal: Bool, to plan: inout Plan) {
        let isProfile = key.hasPrefix(profilePrefix)
        if envelope.deleted {
            if hadLocal, let uuid = UUID(uuidString: String(key.dropFirst(2))) {
                if isProfile { plan.profileDeletions.append(ProfileID(uuid)) } else { plan.proxyDeletions.append(ProxyID(uuid)) }
            }
            plan.state[key] = RecordState(hash: "", modifiedAt: envelope.modifiedAt, deleted: true)
        } else if isProfile, let profile = envelope.profile {
            let synced = syncedForm(profile)
            plan.profileUpserts.append(synced)
            plan.state[key] = RecordState(hash: hash(synced), modifiedAt: envelope.modifiedAt, deleted: false)
        } else if let proxy = envelope.proxy {
            plan.proxyUpserts.append(proxy)
            plan.state[key] = RecordState(hash: hash(proxy), modifiedAt: envelope.modifiedAt, deleted: false)
        }
    }

    /// What is synced of a profile: all but when this device last used it.
    static func syncedForm(_ profile: ConnectionProfile) -> ConnectionProfile {
        var profile = profile
        profile.lastConnectedAt = nil
        return profile
    }

    static func hash<T: Encodable>(_ value: T) -> String {
        guard let data = try? makeEncoder().encode(value) else { return "" }
        return SHA256.hash(data: data).map { String(format: "%02x", $0) }.joined()
    }

    static func makeEncoder() -> JSONEncoder {
        let encoder = JSONEncoder()
        encoder.dateEncodingStrategy = .iso8601
        encoder.outputFormatting = [.sortedKeys]
        return encoder
    }

    static func makeDecoder() -> JSONDecoder {
        let decoder = JSONDecoder()
        decoder.dateDecodingStrategy = .iso8601
        return decoder
    }
}
