import XCTest
import SessionCore
@testable import Persistence

/// Two devices sharing one key-value store, synced by `ProfileSync.plan`
/// the way the app does it: pull and push in one call, after each change.
final class ProfileSyncTests: XCTestCase {
    private final class Device {
        let repository: ProfileRepository
        var state: [String: ProfileSync.RecordState] = [:]

        init() async throws {
            repository = try await ProfileRepository(store: InMemoryProfileStore())
        }

        @discardableResult
        func sync(_ cloud: inout [String: Data], now: Date) async throws -> ProfileSync.Plan {
            let plan = ProfileSync.plan(local: await repository.snapshot, remote: cloud, state: state, now: now)
            try await repository.applySynced(plan)
            cloud.merge(plan.writes) { _, new in new }
            state = plan.state
            return plan
        }
    }

    private func profile(_ name: String, updatedAt: Date = Date(timeIntervalSince1970: 1_000)) -> ConnectionProfile {
        ConnectionProfile(displayName: name, endpoint: RemoteEndpoint(host: "\(name).example", port: 3389),
                          updatedAt: updatedAt)
    }

    private let t0 = Date(timeIntervalSince1970: 2_000)

    func testTheFirstSyncMergesBothListsAndTheSecondChangesNothing() async throws {
        var cloud: [String: Data] = [:]
        let a = try await Device(), b = try await Device()
        try await a.repository.upsert(profile("desk"))
        try await b.repository.upsert(profile("laptop"))
        try await a.repository.upsertProxy(ProxyServer(name: "proxy", host: "p.example", port: 1080))

        try await a.sync(&cloud, now: t0)
        try await b.sync(&cloud, now: t0 + 1)
        try await a.sync(&cloud, now: t0 + 2)

        let namesA = await a.repository.profiles.map(\.displayName)
        let namesB = await b.repository.profiles.map(\.displayName)
        XCTAssertEqual(namesA, ["desk", "laptop"])
        XCTAssertEqual(namesB, ["desk", "laptop"])
        await AsyncAssertEqual(await b.repository.proxies.map(\.name), ["proxy"])

        let again = try await b.sync(&cloud, now: t0 + 3)
        XCTAssertTrue(again.writes.isEmpty, "nothing changed, nothing written")
        XCTAssertFalse(again.changesLocal)
    }

    func testAnEditAndADeletionReachTheOtherDevice() async throws {
        var cloud: [String: Data] = [:]
        let a = try await Device(), b = try await Device()
        var desk = profile("desk")
        try await a.repository.upsert(desk)
        try await a.repository.upsert(profile("old"))
        try await a.sync(&cloud, now: t0)
        try await b.sync(&cloud, now: t0 + 1)

        desk.displayName = "desk renamed"
        try await a.repository.upsert(desk, now: t0 + 2)
        let profiles = await a.repository.profiles
        let old = try XCTUnwrap(profiles.first { $0.displayName == "old" })
        try await a.repository.delete(id: old.id)
        try await a.sync(&cloud, now: t0 + 3)
        try await b.sync(&cloud, now: t0 + 4)

        await AsyncAssertEqual(await b.repository.profiles.map(\.displayName), ["desk renamed"])
    }

    func testWhenUsedIsNotSyncedAndStaysOnTheDevice() async throws {
        var cloud: [String: Data] = [:]
        let a = try await Device(), b = try await Device()
        let desk = profile("desk")
        try await a.repository.upsert(desk)
        try await a.sync(&cloud, now: t0)
        try await b.sync(&cloud, now: t0 + 1)

        try await b.repository.markConnected(id: desk.id, at: t0 + 5)
        let plan = try await b.sync(&cloud, now: t0 + 6)
        XCTAssertTrue(plan.writes.isEmpty, "connecting is not a change to sync")
        let used = await a.repository.profile(id: desk.id)?.lastConnectedAt
        XCTAssertNil(used)
        await AsyncAssertEqual(await b.repository.profile(id: desk.id)?.lastConnectedAt, t0 + 5)
    }

    func testOnTheFirstSyncTheNewerOfTwoCopiesWins() async throws {
        var cloud: [String: Data] = [:]
        let a = try await Device(), b = try await Device()
        var desk = profile("desk", updatedAt: t0)
        try await a.repository.upsert(desk, now: t0)
        try await a.sync(&cloud, now: t0 + 10)

        // B had the same profile from before, edited later than A's entry.
        desk.displayName = "newer on b"
        try await b.repository.upsert(desk, now: t0 + 20)
        try await b.sync(&cloud, now: t0 + 30)
        try await a.sync(&cloud, now: t0 + 31)
        await AsyncAssertEqual(await a.repository.profiles.map(\.displayName), ["newer on b"])
    }

    func testAnEntryFromANewerAppIsLeftAlone() async throws {
        let id = ProfileID()
        var entry = ProfileSync.Envelope(modifiedAt: t0, profile: profile("future"))
        entry.schema = SchemaVersion.current.rawValue + 1
        var cloud = ["p.\(id.rawValue.uuidString)": try ProfileSync.makeEncoder().encode(entry)]
        let a = try await Device()
        let plan = try await a.sync(&cloud, now: t0 + 1)
        XCTAssertEqual(plan.newerEntries, 1)
        XCTAssertTrue(plan.writes.isEmpty)
        await AsyncAssertEqual(await a.repository.profiles.count, 0)
    }

    func testADeletionThereReportsTheCredentialLeftOver() async throws {
        var cloud: [String: Data] = [:]
        let a = try await Device(), b = try await Device()
        let credential = CredentialReference()
        let desk = ConnectionProfile(displayName: "desk", endpoint: RemoteEndpoint(host: "d", port: 3389),
                                     account: RemoteAccount(credentialReference: credential))
        try await a.repository.upsert(desk)
        try await a.sync(&cloud, now: t0)
        try await b.sync(&cloud, now: t0 + 1)
        try await a.repository.delete(id: desk.id)
        try await a.sync(&cloud, now: t0 + 2)

        let plan = ProfileSync.plan(local: await b.repository.snapshot, remote: cloud, state: b.state, now: t0 + 3)
        let orphaned = try await b.repository.applySynced(plan)
        XCTAssertEqual(orphaned, [credential])
    }

    func testOnlyAScreenSharingProfileIsWrittenForTheNewerApp() async throws {
        var cloud: [String: Data] = [:]
        let a = try await Device()
        let desk = profile("desk")
        var mac = profile("mac")
        mac.configuration = .screenSharing(ScreenSharingConfiguration(mode: .highPerformance, curtain: true))
        try await a.repository.upsert(desk)
        try await a.repository.upsert(mac)
        try await a.sync(&cloud, now: t0)

        let decoder = ProfileSync.makeDecoder()
        let schemas = try cloud.values.map { try decoder.decode(ProfileSync.Envelope.self, from: $0) }
            .reduce(into: [String: Int]()) { $0[$1.profile?.displayName ?? ""] = $1.schema }
        XCTAssertEqual(schemas["desk"], SchemaVersion.v5.rawValue, "a 0.6 app on another device still syncs it")
        XCTAssertEqual(schemas["mac"], SchemaVersion.v6.rawValue)

        let b = try await Device()
        try await b.sync(&cloud, now: t0 + 1)
        await AsyncAssertEqual(await b.repository.profile(id: mac.id)?.configuration.screenSharing?.curtain, true)
    }

    func testOnlyAVPNProxyIsWrittenForTheNewerApp() async throws {
        var cloud: [String: Data] = [:]
        let a = try await Device()
        try await a.repository.upsertProxy(ProxyServer(name: "socks", host: "p.example"))
        try await a.repository.upsertProxy(ProxyServer(
            name: "vpn", kind: .softEther, host: "se.example", port: 443,
            vpn: VPNConfiguration(usesPassword: true, username: "me", hub: "VPN")))
        try await a.sync(&cloud, now: t0)

        let decoder = ProfileSync.makeDecoder()
        let schemas = try cloud.values.map { try decoder.decode(ProfileSync.Envelope.self, from: $0) }
            .reduce(into: [String: Int]()) { $0[$1.proxy?.name ?? ""] = $1.schema }
        XCTAssertEqual(schemas["socks"], SchemaVersion.v5.rawValue)
        XCTAssertEqual(schemas["vpn"], SchemaVersion.v7.rawValue)
    }
}

