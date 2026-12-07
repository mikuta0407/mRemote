import SwiftUI
import SessionCore

/// The Screen Sharing half of the connection form
/// (docs/screen-sharing-design.md). RDP's sections are not shown.
struct ScreenSharingProfileSections: View {
    @Bindable var model: ProfileEditorModel

    var body: some View {
        if !AppEnvironment.supportsScreenSharing {
            Section {
                Label("画面共有への接続には iOS 26 以降が必要です。この端末では保存だけできます。",
                      systemImage: "exclamationmark.triangle")
                    .font(.footnote)
                    .foregroundStyle(.orange)
            }
        }
        Section {
            TextField("ユーザー名", text: $model.username)
                .textInputAutocapitalization(.never)
                .autocorrectionDisabled()
                .accessibilityIdentifier("profile-screen-sharing-username-field")
            SecureField("パスワード", text: $model.password)
        } header: {
            Text("Mac のアカウント")
        } footer: {
            Text("Mac にログインするときのユーザー名とパスワードです。パスワードは Keychain にのみ保存されます。")
        }

        Section {
            Picker("モード", selection: $model.screenSharing.mode) {
                Text("自動").tag(ScreenSharingConfiguration.Mode.automatic)
                Text("高パフォーマンス").tag(ScreenSharingConfiguration.Mode.highPerformance)
                Text("標準").tag(ScreenSharingConfiguration.Mode.standard)
            }
            .accessibilityIdentifier("profile-screen-sharing-mode")
            if model.screenSharing.mode != .standard {
                Picker("画面", selection: $model.screenSharing.displays) {
                    Text("この端末に合わせる").tag(ScreenSharingConfiguration.Displays.fitDevice)
                    Text("Mac のディスプレイ").tag(ScreenSharingConfiguration.Displays.macDisplays)
                }
            }
            if model.screenSharing.mode != .highPerformance {
                Picker("標準モードの画質", selection: $model.screenSharing.quality) {
                    Text("自動調整").tag(ScreenSharingConfiguration.Quality.adaptive)
                    Text("フル").tag(ScreenSharingConfiguration.Quality.full)
                }
            }
        } header: {
            Text("モード")
        } footer: {
            Text(modeFooter)
        }

        Section {
            Picker("ほかの人がログイン中のとき", selection: $model.screenSharing.sessionChoice) {
                Text("毎回たずねる").tag(ScreenSharingConfiguration.SessionChoice.ask)
                Text("画面の共有を頼む").tag(ScreenSharingConfiguration.SessionChoice.shareScreen)
                Text("自分のセッション").tag(ScreenSharingConfiguration.SessionChoice.ownSession)
            }
            Toggle("見るだけ（操作しない）", isOn: $model.screenSharing.observeOnly)
            if model.screenSharing.mode != .highPerformance {
                Toggle("Mac の画面を隠す", isOn: $model.screenSharing.curtain)
            }
        } header: {
            Text("セッション")
        } footer: {
            Text("「Mac の画面を隠す」は標準モードのときだけ使えます。接続中、Mac の前の画面には操作中であることだけが表示されます。")
        }

        Section("音声とクリップボード") {
            InheritablePicker(
                title: String(localized: "Mac の音"),
                selection: $model.audioPlayback,
                options: [true, false],
                label: { $0 ? String(localized: "この端末で鳴らす") : String(localized: "鳴らさない") }
            )
            InheritablePicker(
                title: String(localized: "クリップボード"),
                selection: $model.clipboardPolicy,
                options: ClipboardPolicy.allCases,
                label: Formatting.clipboardLabel
            )
        }

        Section("キーボード") {
            InheritablePicker(
                title: String(localized: "レイアウト"),
                selection: $model.keyboardLayout,
                options: KeyboardLayoutPreference.allCases,
                label: { $0 == .us ? String(localized: "US") : String(localized: "日本語（JIS）") }
            )
        }
    }

    private var modeFooter: String {
        switch model.screenSharing.mode {
        case .automatic:
            String(localized: "高パフォーマンス（HEVC 4:4:4、音声つき）で接続し、Mac やネットワークが対応していなければ標準モードにします。")
        case .highPerformance:
            String(localized: "HEVC 4:4:4 の低遅延映像と Mac の音を送ります。macOS 14 以降と Apple シリコンの Mac、UDP 5900〜5902 が届く直接の経路が必要です。")
        case .standard:
            String(localized: "Mac の実際のディスプレイを表示します。古い Mac や、UDP が通らないネットワーク向けです。")
        }
    }
}
