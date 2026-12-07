import SwiftUI

/// The switches for iCloud sync, in the settings (docs/data-and-security.md
/// section 2.4).
struct ICloudSyncSection: View {
    let sync: ICloudSync

    var body: some View {
        Section {
            Toggle("接続先とプロキシを同期", isOn: Binding(
                get: { sync.isEnabled },
                set: { on in Task { await sync.setEnabled(on) } }
            ))
            .disabled(!sync.isEnabled && sync.availability != .available)
            .accessibilityIdentifier("settings-icloud-sync")
            if sync.isEnabled {
                Toggle("パスワードも同期", isOn: Binding(
                    get: { sync.syncsPasswords },
                    set: { on in Task { await sync.setPasswords(on) } }
                ))
                .accessibilityIdentifier("settings-icloud-passwords")
                Toggle("SSH の鍵とパスフレーズも同期", isOn: Binding(
                    get: { sync.syncsSSHKeys },
                    set: { on in Task { await sync.setSSHKeys(on) } }
                ))
                .accessibilityIdentifier("settings-icloud-ssh-keys")
            }
        } header: {
            Text("iCloud")
        } footer: {
            VStack(alignment: .leading, spacing: 6) {
                switch sync.availability {
                case .unsupportedBuild:
                    Text("この版では iCloud を使えません。iCloud で同期できるのは AltStore PAL で配布している版だけです。")
                case .noAccount where !sync.isEnabled:
                    Text("この端末で iCloud にサインインすると使えます。")
                default:
                    Text("同じ Apple アカウントの iPhone・iPad と、接続先とプロキシを同期します。パスワードと鍵は iCloud キーチェーン（エンドツーエンドで暗号化）で同期し、端末の設定で iCloud キーチェーンがオンのときに届きます。全体設定、信頼したホスト鍵と証明書、最後に接続した日時は同期しません。")
                }
                if sync.isEnabled, sync.newerEntries > 0 {
                    Text("新しい版のアプリで保存された接続先・プロキシが \(sync.newerEntries) 件あります。アプリを更新すると同期されます。")
                }
                if let problem = sync.problem {
                    Text(problem).foregroundStyle(.red)
                }
                if sync.isEnabled, let lastSynced = sync.lastSynced {
                    Text("最後の同期: \(lastSynced.formatted(date: .omitted, time: .shortened))")
                }
            }
        }
    }
}
