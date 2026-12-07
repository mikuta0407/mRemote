import Foundation
import Observation
import AppleAdapters
import Persistence
import SessionCore

/// iCloud sync, which the user turns on (docs/data-and-security.md section
/// 2.4). The connection list and proxies go through the iCloud key-value
/// store; passwords and SSH keys, each on a switch of its own, through
/// iCloud Keychain (`KeychainSyncSetting`).
///
/// Only a build Apple signed with the app's iCloud entitlement can use it:
/// the one distributed through App Store Connect. The unsigned IPA, a build
/// inside LiveContainer and the ad-hoc signed Mac app cannot, and say so.
@MainActor
@Observable
final class ICloudSync {
    enum Keys {
        static let profiles = "iCloudSyncProfiles"
        static let passwords = "iCloudSyncPasswords"
        static let sshKeys = "iCloudSyncSSHKeys"
        static let state = "iCloudSyncState"
    }

    enum Availability: Equatable {
        case available
        /// No iCloud account on the device.
        case noAccount
        /// The build has no iCloud entitlement.
        case unsupportedBuild
    }

    private(set) var availability: Availability = .unsupportedBuild
    private(set) var isEnabled: Bool
    private(set) var syncsPasswords: Bool
    private(set) var syncsSSHKeys: Bool
    private(set) var lastSynced: Date?
    /// Entries a newer version of the app wrote, left alone here.
    private(set) var newerEntries = 0
    private(set) var problem: String?

    @ObservationIgnored private weak var environment: AppEnvironment?
    @ObservationIgnored private let store = NSUbiquitousKeyValueStore.default
    @ObservationIgnored private var observer: NSObjectProtocol?
    @ObservationIgnored private var isSyncing = false
    @ObservationIgnored private var needsAnotherPass = false
    @ObservationIgnored private var scheduled: Task<Void, Never>?
    private let logger = AppLog.logger(.app)

    init() {
        let defaults = UserDefaults.standard
        isEnabled = defaults.bool(forKey: Keys.profiles)
        syncsPasswords = defaults.bool(forKey: Keys.passwords)
        syncsSSHKeys = defaults.bool(forKey: Keys.sshKeys)
    }

    /// Once the list is loaded.
    func attach(to environment: AppEnvironment) {
        self.environment = environment
        updateAvailability()
        if isEnabled && availability == .available { begin() }
    }

    private func updateAvailability() {
        // Without the entitlement the store says so by failing to sync.
        if !store.synchronize() {
            availability = .unsupportedBuild
        } else if FileManager.default.ubiquityIdentityToken == nil {
            availability = .noAccount
        } else {
            availability = .available
        }
    }

    // MARK: Switches

    func setEnabled(_ on: Bool) async {
        updateAvailability()
        guard on != isEnabled, !on || availability == .available else { return }
        isEnabled = on
        UserDefaults.standard.set(on, forKey: Keys.profiles)
        if on {
            // A first sync merges the two lists.
            UserDefaults.standard.removeObject(forKey: Keys.state)
            begin()
        } else {
            end()
            await setPasswords(false)
            await setSSHKeys(false)
        }
    }

    func setPasswords(_ on: Bool) async {
        guard on != syncsPasswords, !on || isEnabled else { return }
        syncsPasswords = on
        UserDefaults.standard.set(on, forKey: Keys.passwords)
        await moveSecrets(String(localized: "パスワード")) { try $0.credentials.applySyncSetting() }
    }

    func setSSHKeys(_ on: Bool) async {
        guard on != syncsSSHKeys, !on || isEnabled else { return }
        syncsSSHKeys = on
        UserDefaults.standard.set(on, forKey: Keys.sshKeys)
        await moveSecrets(String(localized: "SSH の鍵")) { try $0.sshKeys.applySyncSetting() }
    }

    private func moveSecrets(_ what: String, _ move: @escaping @Sendable (Repositories) throws -> Void) async {
        guard let environment else { return }
        let repositories = Repositories(credentials: environment.credentials, sshKeys: environment.sshKeys)
        do {
            try await Task.detached { try move(repositories) }.value
        } catch {
            problem = String(localized: "\(what)を移せませんでした（\(String(describing: error))）。")
            logger.error("moving keychain items for sync failed")
        }
    }

    private struct Repositories: Sendable {
        let credentials: any CredentialRepository
        let sshKeys: any SSHKeyRepository
    }

    // MARK: Syncing

    private func begin() {
        guard observer == nil else { return }
        observer = NotificationCenter.default.addObserver(
            forName: NSUbiquitousKeyValueStore.didChangeExternallyNotification, object: store, queue: .main
        ) { [weak self] note in
            let reason = note.userInfo?[NSUbiquitousKeyValueStoreChangeReasonKey] as? Int
            MainActor.assumeIsolated { self?.storeChanged(reason: reason) }
        }
        store.synchronize()
        scheduleSync()
    }

    private func end() {
        if let observer { NotificationCenter.default.removeObserver(observer) }
        observer = nil
        scheduled?.cancel()
        UserDefaults.standard.removeObject(forKey: Keys.state)
        lastSynced = nil
        newerEntries = 0
        problem = nil
    }

    private func storeChanged(reason: Int?) {
        switch reason {
        case NSUbiquitousKeyValueStoreAccountChange:
            // Another account's entries: what this device knew of the old
            // one says nothing about them.
            UserDefaults.standard.removeObject(forKey: Keys.state)
            updateAvailability()
        case NSUbiquitousKeyValueStoreQuotaViolationChange:
            problem = String(localized: "iCloud の容量（1 MB）を超えたため、一部を同期できません。")
        default:
            break
        }
        scheduleSync(after: .zero)
    }

    /// After a change here or there; changes close together sync once.
    func scheduleSync(after delay: Duration = .milliseconds(500)) {
        guard isEnabled, availability == .available else { return }
        scheduled?.cancel()
        scheduled = Task { [weak self] in
            try? await Task.sleep(for: delay)
            guard !Task.isCancelled else { return }
            await self?.sync()
        }
    }

    private func sync() async {
        guard isEnabled, let environment, let repository = environment.repository else { return }
        if isSyncing {
            needsAnotherPass = true
            return
        }
        isSyncing = true
        defer { isSyncing = false }
        repeat {
            needsAnotherPass = false
            await syncOnce(environment: environment, repository: repository)
        } while needsAnotherPass && isEnabled
    }

    private func syncOnce(environment: AppEnvironment, repository: ProfileRepository) async {
        var remote: [String: Data] = [:]
        for (key, value) in store.dictionaryRepresentation where ProfileSync.isSyncKey(key) {
            if let data = value as? Data { remote[key] = data }
        }
        let plan = ProfileSync.plan(local: await repository.snapshot, remote: remote, state: loadState())
        do {
            let orphaned = try await repository.applySynced(plan)
            for reference in orphaned { try? environment.credentials.delete(reference) }
        } catch {
            problem = String(localized: "同期した接続先を保存できませんでした（\(String(describing: error))）。")
            logger.error("applying synced profiles failed")
            return
        }
        for (key, data) in plan.writes { store.set(data, forKey: key) }
        saveState(plan.state)
        newerEntries = plan.newerEntries
        lastSynced = Date()
        if problem != nil && plan.writes.isEmpty == false { problem = nil }
        if plan.changesLocal { await environment.refresh() }
    }

    private func loadState() -> [String: ProfileSync.RecordState] {
        guard let data = UserDefaults.standard.data(forKey: Keys.state) else { return [:] }
        let decoder = JSONDecoder()
        decoder.dateDecodingStrategy = .iso8601
        return (try? decoder.decode([String: ProfileSync.RecordState].self, from: data)) ?? [:]
    }

    private func saveState(_ state: [String: ProfileSync.RecordState]) {
        let encoder = JSONEncoder()
        encoder.dateEncodingStrategy = .iso8601
        UserDefaults.standard.set(try? encoder.encode(state), forKey: Keys.state)
    }
}
