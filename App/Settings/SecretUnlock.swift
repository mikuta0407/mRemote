import LocalAuthentication
import SessionCore
import SwiftUI

/// Face ID, Touch ID or the device passcode before a connection uses a
/// saved password or key (docs/data-and-security.md 2.5). Off by default,
/// per device: it guards this device's use of the secrets, and the secrets
/// themselves may sync to devices with their own setting.
///
/// It is a gate in front of connecting, not an access control on the
/// keychain items: an item that needs biometry cannot sync through iCloud
/// Keychain, which the user may have turned on for the same secrets.
enum SecretUnlock {
    static let key = "requiresAuthenticationForSecrets"

    static var isRequired: Bool { UserDefaults.standard.bool(forKey: key) }

    /// "Face ID", "Touch ID", or the passcode where neither is set up.
    static var methodName: String {
        let context = LAContext()
        _ = context.canEvaluatePolicy(.deviceOwnerAuthenticationWithBiometrics, error: nil)
        switch context.biometryType {
        case .faceID: return "Face ID"
        case .touchID: return "Touch ID"
        case .opticID: return "Optic ID"
        default: return String(localized: "パスコード")
        }
    }

    /// Whether this device can ask at all (a passcode at least).
    static var isAvailable: Bool {
        LAContext().canEvaluatePolicy(.deviceOwnerAuthentication, error: nil)
    }

    /// True when the owner confirmed, or when nothing needs confirming.
    @MainActor
    static func confirm(reason: String) async -> Bool {
        let context = LAContext()
        context.localizedFallbackTitle = String(localized: "パスコードを入力")
        do {
            return try await context.evaluatePolicy(.deviceOwnerAuthentication, localizedReason: reason)
        } catch {
            return false
        }
    }

    /// Whether connecting to `profile` would use something saved.
    static func usesSavedSecrets(_ profile: ConnectionProfile) -> Bool {
        if profile.account.credentialReference != nil { return true }
        if profile.configuration.ssh?.authentication.keyID != nil { return true }
        if profile.configuration.rdp?.gateway?.account.credentialReference != nil { return true }
        return false
    }
}

/// The switch, in Settings.
/// Whether a session's screen is covered while the app is not in front, so
/// that the app switcher does not show it. Off by default.
enum SwitcherCover {
    static let key = "coversSessionInSwitcher"
}

struct SecretUnlockSection: View {
    @AppStorage(SecretUnlock.key) private var isRequired = false
    @AppStorage(SwitcherCover.key) private var coversInSwitcher = false
    @State private var isConfirming = false

    var body: some View {
        Section {
            Toggle(String(localized: "保存したパスワードと鍵を使う前に \(SecretUnlock.methodName) で確認"), isOn: Binding(
                get: { isRequired },
                set: { on in
                    // Turning it on asks once, so a device that cannot
                    // confirm never locks its own connections away.
                    guard on else { isRequired = false; return }
                    isConfirming = true
                    Task {
                        isRequired = await SecretUnlock.confirm(reason: String(localized: "確認を有効にします"))
                        isConfirming = false
                    }
                }))
                .disabled(isConfirming || !SecretUnlock.isAvailable)
                .accessibilityIdentifier("settings-secret-unlock")
            #if !targetEnvironment(macCatalyst)
            Toggle("アプリスイッチャーでセッションの画面を隠す", isOn: $coversInSwitcher)
                .accessibilityIdentifier("settings-switcher-cover")
            #endif
        } header: {
            Text("セキュリティ")
        } footer: {
            Text(SecretUnlock.isAvailable
                 ? "保存したパスワードや SSH の鍵を使う接続を始めるときに、本人確認をします。画面を隠す設定は、アプリから離れている間、接続中の画面の代わりに接続先の名前だけを表示します。どちらもこの端末だけの設定です。"
                 : "この端末にはパスコードが設定されていないため、本人確認は使えません。画面を隠す設定は、アプリから離れている間、接続中の画面の代わりに接続先の名前だけを表示します。")
        }
    }
}
