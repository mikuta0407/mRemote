import Foundation
import UIKit
import AppleAdapters
import InputCore
import Persistence
import SessionCore
import SSHProtocol

/// Lets the UI test drive the real screens without a Windows host, a Keychain
/// entitlement or a file store that would leak between runs.
///
/// It is keyed off a launch argument so a Debug build is exercised as it
/// runs, and it only ever substitutes the outermost dependencies - the views
/// and models under test are the shipping ones. A Release build never turns
/// it on: what ships reads no stand-in hosts or keys from its launch.
enum UITestConfiguration {
    static let launchArgument = "-mremote-ui-testing"

    static var isActive: Bool {
        #if DEBUG
        ProcessInfo.processInfo.arguments.contains(launchArgument)
        #else
        false
        #endif
    }

    /// Asks for UIKit's own transitions to run without animation. Now and
    /// then one of the many layer animations of a sheet sliding in never
    /// reports its end (iOS 27.1, seen on the iPhone Duo), and XCTest then
    /// waits a minute per step for the app to come to rest. Opt-in: with
    /// animations off, SwiftUI is late to report where the floating buttons
    /// went when the keyboard comes up, which the keyboard tests rely on.
    static let withoutAnimationsArgument = "-mremote-ui-testing-without-animations"

    /// Device settings a test changes through the UI, cleared on launch so
    /// one test's choice is not the next one's starting point.
    static let resetDefaultsKeys = [
        LaptopDeckPreference.storageKey,
        LaptopDeckPreference.foldedLandscapeStorageKey,
        LaptopDeckPlacement.storageKey,
        LaptopDeckArrangement.splitInLandscapeStorageKey,
        KeyboardButtonTarget.storageKey,
        FloatingButtonsIdleStyle.storageKey,
        KeyShortcutList.storageKey,
        DeckShortcutStrip.storageKey,
        ExternalDisplayMode.storageKey,
        PencilInput.storageKey,
        MacSwipeGestureMode.storageKey,
        MacPinchGestures.storageKey,
        FoldResolutionPolicy.storageKey,
        DesktopSafeAreaPolicy.storageKey,
        DeckLayout.portraitFractionKey,
        DeckLayout.landscapeFractionKey,
        DeckLayout.splitFractionKey,
        FloatingDeckFrame.storageKey,
    ]

    @MainActor
    static func makeEnvironment() -> AppEnvironment {
        if ProcessInfo.processInfo.arguments.contains(withoutAnimationsArgument) {
            UIView.setAnimationsEnabled(false)
        }
        for key in resetDefaultsKeys {
            UserDefaults.standard.removeObject(forKey: key)
        }
        let seeded = ConnectionProfile(
            displayName: "テスト接続先",
            endpoint: RemoteEndpoint(host: "desk.example", port: 3389),
            account: RemoteAccount(username: "tester", domain: nil)
        )
        var profiles = ProcessInfo.processInfo.arguments.contains(storeScreenshotsArgument)
            ? storeScreenshotProfiles : [seeded]
        let credentials = InMemoryCredentialRepository()
        let knownHosts = InMemoryKnownHostRepository()
        let keys = InMemorySSHKeyRepository()
        var factories: [any RemoteSessionFactory] = [FakeSessionFactory()]
        // A real sshd for the live SSH UI test (AppUITests/LiveSSHUITests):
        // the profile and its key come from the test, in memory only.
        let environment = ProcessInfo.processInfo.environment
        if let portText = environment["MREMOTE_UITEST_SSH_PORT"], let port = UInt16(portText),
           let user = environment["MREMOTE_UITEST_SSH_USER"],
           let keyBase64 = environment["MREMOTE_UITEST_SSH_KEY"], let keyFile = Data(base64Encoded: keyBase64),
           let key = try? OpenSSHKey(parsing: keyFile) {
            let metadata = SSHKeyMetadata(
                name: "テスト鍵", keyType: key.keyType, publicKey: key.publicKeyLine,
                fingerprint: key.fingerprint, isEncrypted: key.isEncrypted)
            try? keys.store(metadata, privateKey: keyFile)
            profiles.append(ConnectionProfile(
                displayName: environment["MREMOTE_UITEST_SSH_NAME"] ?? "テスト SSH",
                endpoint: RemoteEndpoint(host: environment["MREMOTE_UITEST_SSH_HOST"] ?? "127.0.0.1", port: port),
                account: RemoteAccount(username: user),
                configuration: .ssh(SSHConfiguration(
                    authentication: SSHAuthentication(keyID: metadata.id),
                    startupCommand: environment["MREMOTE_UITEST_SSH_STARTUP"],
                    tmux: Self.tmuxSettings(environment["MREMOTE_UITEST_SSH_TMUX"])))))
            factories.append(SSHSessionFactory(credentials: credentials, knownHosts: knownHosts, keys: keys))
        }
        return AppEnvironment(
            store: InMemoryProfileStore(document: ProfileDocument(profiles: profiles)),
            credentials: credentials,
            trust: InMemoryTrustRepository(),
            knownHosts: knownHosts,
            sshKeys: keys,
            factories: SessionFactoryRegistry(factories: factories)
        )
    }

    /// Connections as someone might have them, in place of the test's own,
    /// for the App Store screenshots (AppUITests/StoreScreenshotsUITests).
    static let storeScreenshotsArgument = "-mremote-ui-testing-store-screenshots"

    private static var storeScreenshotProfiles: [ConnectionProfile] {
        var mac = RDPConfiguration()
        mac.platform = .macOS
        let bastion = ConnectionProfile(
            displayName: "踏み台", endpoint: RemoteEndpoint(host: "gate.home.arpa", port: 22),
            account: RemoteAccount(username: "ops"), configuration: .ssh(SSHConfiguration()))
        return [
            ConnectionProfile(
                displayName: "Windows デスクトップ", endpoint: RemoteEndpoint(host: "desktop.home.arpa", port: 3389),
                account: RemoteAccount(username: "user")),
            ConnectionProfile(
                displayName: "Mac mini", endpoint: RemoteEndpoint(host: "macmini.home.arpa", port: 3389),
                account: RemoteAccount(username: "user"), configuration: .rdp(mac)),
            ConnectionProfile(
                displayName: "iMac（画面共有）", endpoint: RemoteEndpoint(host: "imac.local", port: 5900),
                account: RemoteAccount(username: "user"), configuration: .screenSharing(ScreenSharingConfiguration())),
            ConnectionProfile(
                displayName: "仕事の PC", endpoint: RemoteEndpoint(host: "pc01.office.example", port: 3389),
                account: RemoteAccount(username: "user", domain: "OFFICE")),
            bastion,
            ConnectionProfile(
                displayName: "開発サーバー", endpoint: RemoteEndpoint(host: "dev.home.arpa", port: 22),
                account: RemoteAccount(username: "dev"), configuration: .ssh(SSHConfiguration(jumpProfileID: bastion.id))),
        ]
    }

    /// MREMOTE_UITEST_SSH_TMUX: off (when unset - a run against this Mac
    /// must not look at the developer's own tmux), ask, ask-cc, auto:NAME
    /// or auto-cc:NAME.
    private static func tmuxSettings(_ value: String?) -> SSHTmuxSettings {
        let parts = (value ?? "off").split(separator: ":", maxSplits: 1).map(String.init)
        let name = parts.count > 1 ? parts[1] : nil
        switch parts.first {
        case "ask": return SSHTmuxSettings(attach: .ask)
        case "ask-cc": return SSHTmuxSettings(attach: .ask, controlMode: true)
        case "auto": return SSHTmuxSettings(attach: .automatic, sessionName: name)
        case "auto-cc": return SSHTmuxSettings(attach: .automatic, sessionName: name, controlMode: true)
        default: return SSHTmuxSettings(attach: .off)
        }
    }
}
