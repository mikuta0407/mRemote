import AppleAdapters
import SessionCore
import SwiftUI
import UniformTypeIdentifiers

/// Adds or edits an in-app VPN: an imported `.ovpn`, or a SoftEther server.
/// Secrets go to the Keychain on save; the store keeps only references.
struct VPNEditorView: View {
    @Environment(\.dismiss) private var dismiss
    @Environment(AppEnvironment.self) private var environment
    let original: ProxyServer
    let onSave: (ProxyServer) -> Void

    @State private var name: String
    // OpenVPN
    @State private var profileText: String?
    @State private var profileName: String
    @State private var summary: OpenVPNProfileSummary?
    @State private var isImporting = false
    @State private var importError: String?
    @State private var keyPassphrase = ""
    // SoftEther
    @State private var host: String
    @State private var portText: String
    @State private var hub: String
    @State private var pinnedCertificate: String?
    // Both
    @State private var username: String
    @State private var password = ""
    @State private var testState: TestState = .idle
    @State private var question: CertificateQuestion?

    enum TestState: Equatable {
        case idle
        case running
        case succeeded(String)
        case failed(String)
    }

    init(proxy: ProxyServer, onSave: @escaping (ProxyServer) -> Void) {
        original = proxy
        self.onSave = onSave
        let vpn = proxy.vpn ?? VPNConfiguration(usesPassword: proxy.kind == .softEther)
        _name = State(initialValue: proxy.name)
        _profileName = State(initialValue: vpn.profileName)
        _host = State(initialValue: proxy.host)
        _portText = State(initialValue: proxy.host.isEmpty ? "" : String(proxy.port))
        _hub = State(initialValue: vpn.hub)
        _username = State(initialValue: vpn.username)
        _pinnedCertificate = State(initialValue: vpn.trustedCertificateSHA256)
    }

    private var isOpenVPN: Bool { original.kind == .openVPN }
    private var isNew: Bool { original.vpn == nil }
    private var vpn: VPNConfiguration { original.vpn ?? VPNConfiguration() }

    private var usesPassword: Bool { isOpenVPN ? (summary?.usesPassword ?? vpn.usesPassword) : true }
    private var asksPassphrase: Bool { isOpenVPN && (summary?.hasEncryptedKey ?? (vpn.keyPassphrase != nil)) }

    private var port: UInt16? {
        let trimmed = portText.trimmingCharacters(in: .whitespaces)
        if trimmed.isEmpty { return ProxyKind.softEther.defaultPort }
        guard let value = UInt16(trimmed), value > 0 else { return nil }
        return value
    }

    private var trimmedHost: String {
        let trimmed = host.trimmingCharacters(in: .whitespaces)
        if trimmed.hasPrefix("["), trimmed.hasSuffix("]") { return String(trimmed.dropFirst().dropLast()) }
        return trimmed
    }

    private var isValid: Bool {
        let signsIn = !usesPassword || !username.trimmingCharacters(in: .whitespaces).isEmpty
        if isOpenVPN { return (profileText != nil || vpn.profile != nil) && signsIn }
        return !trimmedHost.isEmpty && port != nil && !hub.trimmingCharacters(in: .whitespaces).isEmpty && signsIn
    }

    var body: some View {
        NavigationStack {
            Form {
                Section {
                    TextField("名前（任意）", text: $name)
                        .accessibilityIdentifier("vpn-name-field")
                }
                if isOpenVPN { openVPNSection } else { softEtherSection }
                if usesPassword || asksPassphrase { signInSection }
                testSection
            }
            .navigationTitle(isNew ? (isOpenVPN ? "OpenVPN を追加" : "SoftEther VPN を追加") : "VPN を編集")
            .keepsNavigationBarOnScroll()
            .navigationBarTitleDisplayMode(.inline)
            .toolbar {
                ToolbarItem(placement: .cancellationAction) {
                    Button("キャンセル") { dismiss() }
                }
                ToolbarItem(placement: .confirmationAction) {
                    Button("保存") { save() }
                        .disabled(!isValid)
                        .accessibilityIdentifier("vpn-save")
                }
            }
            .fileImporter(isPresented: $isImporting, allowedContentTypes: Self.profileTypes) { result in
                importProfile(result)
            }
            .alert("このサーバーを信頼しますか？", isPresented: Binding(
                get: { question != nil },
                set: { if !$0 { question?.answer(false); question = nil } }
            ), presenting: question) { question in
                Button("信頼する") {
                    question.answer(true)
                    self.question = nil
                }
                Button("キャンセル", role: .cancel) {
                    question.answer(false)
                    self.question = nil
                }
            } message: { question in
                Text("SoftEther VPN サーバーの証明書を初めて受け取りました。サーバーの管理画面で表示される SHA-256 と同じか確認してください。\n\n\(Self.grouped(question.sha256))")
            }
        }
        .onAppear(perform: loadSavedProfile)
    }

    // MARK: - Sections

    private var openVPNSection: some View {
        Section {
            if let summary {
                LabeledContent("設定ファイル", value: profileName.isEmpty ? String(localized: "読み込み済み") : profileName)
                LabeledContent("サーバー", value: summary.firstRemoteDescription)
                if summary.remotes.count > 1 {
                    Text("ほかに \(summary.remotes.count - 1) 台。つながらないときは順に試します。")
                        .font(.caption)
                        .foregroundStyle(.secondary)
                }
                LabeledContent("サインイン", value: summary.hasClientCertificate
                    ? (summary.usesPassword ? String(localized: "証明書とパスワード") : String(localized: "証明書"))
                    : String(localized: "ユーザー名とパスワード"))
            }
            Button(summary == nil ? "設定ファイル（.ovpn）を読み込む…" : "別の設定ファイルを読み込む…") {
                isImporting = true
            }
            .accessibilityIdentifier("vpn-import")
            if let importError {
                Text(importError).font(.caption).foregroundStyle(.red)
            }
        } header: {
            Text("OpenVPN")
        } footer: {
            Text("証明書や鍵を中に含めた .ovpn を読み込みます（別ファイルを参照するものは使えません）。端末全体ではなく、このアプリの接続だけが VPN を通ります。設定ファイルはキーチェーンに保存します。")
        }
    }

    private var softEtherSection: some View {
        Section {
            TextField("サーバー", text: $host, prompt: Text(verbatim: "vpn.example.com"))
                .textInputAutocapitalization(.never)
                .autocorrectionDisabled()
                .keyboardType(.URL)
                .accessibilityIdentifier("vpn-host-field")
            TextField("ポート", text: $portText, prompt: Text(verbatim: "443"))
                .keyboardType(.numberPad)
                .accessibilityIdentifier("vpn-port-field")
            TextField("仮想 HUB", text: $hub, prompt: Text(verbatim: "VPN"))
                .textInputAutocapitalization(.never)
                .autocorrectionDisabled()
                .accessibilityIdentifier("vpn-hub-field")
            if let pinnedCertificate {
                LabeledContent("サーバー証明書") {
                    Text(Self.grouped(pinnedCertificate)).font(.caption.monospaced()).multilineTextAlignment(.trailing)
                }
                Button("証明書の確認をやり直す", role: .destructive) { self.pinnedCertificate = nil }
            }
        } header: {
            Text("SoftEther VPN")
        } footer: {
            Text("SoftEther 独自のプロトコルで接続し、仮想 HUB の DHCP（SecureNAT など）からアドレスを受け取ります。サーバー証明書は初回の接続テストで確認し、以後はその証明書だけを信頼します。")
        }
    }

    private var signInSection: some View {
        Section("サインイン") {
            if usesPassword {
                TextField("ユーザー名", text: $username)
                    .textInputAutocapitalization(.never)
                    .autocorrectionDisabled()
                    .textContentType(.username)
                    .accessibilityIdentifier("vpn-username-field")
                SecureField(vpn.password == nil ? "パスワード" : "パスワード（変更するときだけ）", text: $password)
                    .textContentType(.password)
                    .accessibilityIdentifier("vpn-password-field")
            }
            if asksPassphrase {
                SecureField(vpn.keyPassphrase == nil ? "鍵のパスフレーズ" : "鍵のパスフレーズ（変更するときだけ）",
                            text: $keyPassphrase)
                    .accessibilityIdentifier("vpn-passphrase-field")
            }
        }
    }

    private var testSection: some View {
        Section {
            Button {
                Task { await runTest() }
            } label: {
                HStack {
                    Text("接続テスト")
                    if testState == .running {
                        Spacer()
                        ProgressView()
                    }
                }
            }
            .disabled(!isValid || testState == .running)
            .accessibilityIdentifier("vpn-test")
            switch testState {
            case .succeeded(let text):
                Label(text, systemImage: "checkmark.circle.fill").foregroundStyle(.green).font(.callout)
            case .failed(let text):
                Label(text, systemImage: "xmark.octagon.fill").foregroundStyle(.red).font(.callout)
            default:
                EmptyView()
            }
        } footer: {
            Text("VPN を一度つないで、受け取ったアドレスを表示してから切ります。")
        }
    }

    // MARK: - Actions

    static var profileTypes: [UTType] {
        var types: [UTType] = [.plainText, .data]
        if let ovpn = UTType(filenameExtension: "ovpn") { types.insert(ovpn, at: 0) }
        return types
    }

    private func loadSavedProfile() {
        guard isOpenVPN, profileText == nil, summary == nil, let reference = vpn.profile,
              let text = try? environment.credentials.password(for: reference) else { return }
        summary = OpenVPNProfileSummary(text)
    }

    private func importProfile(_ result: Result<URL, Error>) {
        importError = nil
        switch result {
        case .failure(let error):
            importError = error.localizedDescription
        case .success(let url):
            let scoped = url.startAccessingSecurityScopedResource()
            defer { if scoped { url.stopAccessingSecurityScopedResource() } }
            guard let data = try? Data(contentsOf: url), data.count <= 512 * 1024,
                  let text = String(data: data, encoding: .utf8) ?? String(data: data, encoding: .isoLatin1) else {
                importError = String(localized: "ファイルを読めませんでした。")
                return
            }
            guard let parsed = OpenVPNProfileSummary(text) else {
                importError = String(localized: "OpenVPN のクライアント設定ファイルではないようです（client と remote が必要です）。")
                return
            }
            profileText = text
            summary = parsed
            profileName = url.lastPathComponent
            if name.trimmingCharacters(in: .whitespaces).isEmpty {
                name = url.deletingPathExtension().lastPathComponent
            }
            testState = .idle
        }
    }

    /// What the tunnel needs, from this screen and, for what was not
    /// retyped, the Keychain.
    private func currentSettings() -> VPNTunnelSettings? {
        let credentials = environment.credentials
        func saved(_ reference: CredentialReference?) -> String? {
            reference.flatMap { try? credentials.password(for: $0) }
        }
        let kind: VPNTunnelSettings.Kind
        if isOpenVPN {
            guard let text = profileText ?? saved(vpn.profile) else { return nil }
            kind = .openVPN(profile: text)
        } else {
            guard let port else { return nil }
            kind = .softEther(host: trimmedHost, port: port, hub: hub.trimmingCharacters(in: .whitespaces))
        }
        return VPNTunnelSettings(
            kind: kind,
            username: usesPassword ? username.trimmingCharacters(in: .whitespaces) : nil,
            password: usesPassword ? (password.isEmpty ? saved(vpn.password) : password) : nil,
            keyPassphrase: asksPassphrase ? (keyPassphrase.isEmpty ? saved(vpn.keyPassphrase) : keyPassphrase) : nil,
            trustedCertificate: pinnedCertificate.flatMap(Data.init(hexString:)))
    }

    @MainActor
    private func runTest() async {
        guard let settings = currentSettings() else { return }
        testState = .running
        let displayName = name.isEmpty ? (isOpenVPN ? "OpenVPN" : "SoftEther") : name
        let handler: VPNTunnel.CertificateHandler = { _, sha256 in
            await withCheckedContinuation { continuation in
                Task { @MainActor in
                    question = CertificateQuestion(sha256: sha256.hexString) { accepted in
                        if accepted { pinnedCertificate = sha256.hexString }
                        continuation.resume(returning: accepted)
                    }
                }
            }
        }
        do {
            let endpoint = try await VPNTunnelManager.shared.test(name: displayName, settings: settings, certificate: handler)
            var lines = [String(localized: "つながりました: \(endpoint.address)")]
            if !endpoint.dnsServers.isEmpty { lines.append("DNS \(endpoint.dnsServers)") }
            if !endpoint.cipher.isEmpty { lines.append(endpoint.cipher) }
            testState = .succeeded(lines.joined(separator: " · "))
        } catch let error as RemoteSessionError {
            testState = .failed(Formatting.errorLabel(error))
        } catch {
            testState = .failed(String(describing: error))
        }
    }

    private func save() {
        let credentials = environment.credentials
        var configuration = vpn
        var proxy = original
        proxy.name = name.trimmingCharacters(in: .whitespaces)
        func store(_ text: String, in reference: CredentialReference?) -> CredentialReference? {
            let target = reference ?? CredentialReference()
            do {
                try credentials.store(password: text, for: target)
                return target
            } catch {
                return reference
            }
        }
        if isOpenVPN {
            if let profileText {
                configuration.profile = store(profileText, in: configuration.profile)
                configuration.profileName = profileName
            }
            if let remote = summary?.remotes.first {
                proxy.host = remote.host
                proxy.port = remote.port
            }
            configuration.usesPassword = usesPassword
        } else {
            proxy.host = trimmedHost
            proxy.port = port ?? ProxyKind.softEther.defaultPort
            configuration.hub = hub.trimmingCharacters(in: .whitespaces)
            configuration.usesPassword = true
            configuration.trustedCertificateSHA256 = pinnedCertificate
        }
        configuration.username = usesPassword ? username.trimmingCharacters(in: .whitespaces) : ""
        if usesPassword {
            if !password.isEmpty { configuration.password = store(password, in: configuration.password) }
        } else {
            configuration.password = nil
        }
        if asksPassphrase {
            if !keyPassphrase.isEmpty { configuration.keyPassphrase = store(keyPassphrase, in: configuration.keyPassphrase) }
        } else {
            configuration.keyPassphrase = nil
        }
        proxy.vpn = configuration
        onSave(proxy)
        dismiss()
    }

    /// "44a3 1b73 …", in groups of four, two lines.
    static func grouped(_ hex: String) -> String {
        var groups: [String] = []
        var index = hex.startIndex
        while index < hex.endIndex {
            let end = hex.index(index, offsetBy: 4, limitedBy: hex.endIndex) ?? hex.endIndex
            groups.append(String(hex[index..<end]))
            index = end
        }
        let half = (groups.count + 1) / 2
        return groups.prefix(half).joined(separator: " ") + "\n" + groups.dropFirst(half).joined(separator: " ")
    }
}

/// A certificate the connection test is waiting on.
final class CertificateQuestion: Identifiable {
    let sha256: String
    private var reply: ((Bool) -> Void)?

    init(sha256: String, reply: @escaping (Bool) -> Void) {
        self.sha256 = sha256
        self.reply = reply
    }

    func answer(_ accepted: Bool) {
        reply?(accepted)
        reply = nil
    }
}
