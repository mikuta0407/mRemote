import Foundation
import AppleAdapters
import Network
import Observation
import SessionCore
import SwiftUI

/// Computers on the local network that say what they offer through
/// Bonjour: a Mac's Screen Sharing (`_rfb._tcp`), Remote Login
/// (`_ssh._tcp`) and RDP servers that announce themselves (`_rdp._tcp`).
/// Browsing starts only when the user opens the list, so the local network
/// permission is asked for then and not at launch.
@MainActor
@Observable
final class NearbyComputers {
    struct Computer: Identifiable, Hashable {
        /// The Bonjour name ("mikuta0407 の Mac mini").
        let name: String
        var services: [ProtocolKind: Service]
        var id: String { name }
    }

    struct Service: Hashable {
        let kind: ProtocolKind
        let endpoint: NWEndpoint
        let type: String
        let domain: String
    }

    private(set) var computers: [Computer] = []
    private(set) var problem: String?
    private var browsers: [NWBrowser] = []
    private var found: [ProtocolKind: Set<NWBrowser.Result>] = [:]

    private nonisolated static let logger = AppLog.logger(.app)

    static let types: [(String, ProtocolKind)] = [
        ("_rfb._tcp", .screenSharing), ("_ssh._tcp", .ssh), ("_rdp._tcp", .rdp),
    ]

    func start() {
        guard browsers.isEmpty else { return }
        for (type, kind) in Self.types {
            let browser = NWBrowser(for: .bonjour(type: type, domain: nil), using: .tcp)
            browser.browseResultsChangedHandler = { [weak self] results, _ in
                Task { @MainActor in self?.update(kind, results) }
            }
            browser.stateUpdateHandler = { [weak self] state in
                Self.logger.info("bonjour \(type, privacy: .public): \(String(describing: state), privacy: .public)")
                guard case .failed(let error) = state else { return }
                Task { @MainActor in
                    self?.problem = String(localized: "近くのコンピューターを探せませんでした（\(error.localizedDescription)）。設定アプリでローカルネットワークへのアクセスを許可してください。")
                }
            }
            browser.start(queue: .main)
            browsers.append(browser)
        }
    }

    func stop() {
        for browser in browsers { browser.cancel() }
        browsers.removeAll()
    }

    private func update(_ kind: ProtocolKind, _ results: Set<NWBrowser.Result>) {
        found[kind] = results
        var byName: [String: Computer] = [:]
        for (kind, results) in found {
            for result in results {
                guard case let .service(name, type, domain, _) = result.endpoint else { continue }
                let service = Service(kind: kind, endpoint: result.endpoint, type: type, domain: domain)
                byName[name, default: Computer(name: name, services: [:])].services[kind] = service
            }
        }
        computers = byName.values.sorted { $0.name.localizedStandardCompare($1.name) == .orderedAscending }
    }

    /// The host name the service is at ("Mac-mini.local"), for a profile:
    /// a name rather than an address, which DHCP may change.
    static func resolveHost(_ service: Service) async -> (host: String, port: UInt16)? {
        guard case let .service(name, type, domain, _) = service.endpoint else { return nil }
        return await withCheckedContinuation { continuation in
            let resolver = ServiceResolver(name: name, type: type, domain: domain) { result in
                continuation.resume(returning: result)
            }
            resolver.start()
        }
    }
}

/// NetService's resolve, the one Bonjour call that yields the host name.
private final class ServiceResolver: NSObject, NetServiceDelegate, @unchecked Sendable {
    private let service: NetService
    private var completion: ((host: String, port: UInt16)?) -> Void
    private var keepAlive: ServiceResolver?

    init(name: String, type: String, domain: String, completion: @escaping ((host: String, port: UInt16)?) -> Void) {
        service = NetService(domain: domain, type: type, name: name)
        self.completion = completion
        super.init()
        service.delegate = self
    }

    func start() {
        keepAlive = self
        DispatchQueue.main.async {
            self.service.schedule(in: .main, forMode: .common)
            self.service.resolve(withTimeout: 5)
        }
    }

    private func finish(_ result: (host: String, port: UInt16)?) {
        let completion = self.completion
        self.completion = { _ in }
        service.stop()
        keepAlive = nil
        completion(result)
    }

    func netServiceDidResolveAddress(_ sender: NetService) {
        guard let host = sender.hostName else { return finish(nil) }
        let trimmed = host.hasSuffix(".") ? String(host.dropLast()) : host
        finish((trimmed, UInt16(clamping: sender.port)))
    }

    func netService(_ sender: NetService, didNotResolve errorDict: [String: NSNumber]) {
        finish(nil)
    }
}

/// The sheet: computers nearby, and what each offers.
struct NearbyComputersView: View {
    @Environment(AppEnvironment.self) private var environment
    @State private var nearby = NearbyComputers()
    @State private var resolving: String?
    let onAdd: (ConnectionProfile) -> Void

    var body: some View {
        List {
            if let problem = nearby.problem {
                Label(problem, systemImage: "exclamationmark.triangle")
                    .font(.footnote)
                    .foregroundStyle(.orange)
            }
            if nearby.computers.isEmpty {
                HStack {
                    ProgressView()
                    Text("探しています…").foregroundStyle(.secondary)
                }
            }
            ForEach(nearby.computers) { computer in
                Section(computer.name) {
                    ForEach(Self.order.filter { computer.services[$0] != nil }, id: \.self) { kind in
                        Button {
                            Task { await add(computer, kind) }
                        } label: {
                            HStack {
                                Label(Self.label(kind), systemImage: Self.symbol(kind))
                                Spacer()
                                if resolving == "\(computer.name)-\(kind)" { ProgressView() }
                            }
                        }
                        .accessibilityIdentifier("nearby-\(kind.rawValue)-\(computer.name)")
                    }
                }
            }
        }
        .navigationTitle("近くのコンピューター")
        .keepsNavigationBarOnScroll()
        .onAppear { nearby.start() }
        .onDisappear { nearby.stop() }
    }

    private static let order: [ProtocolKind] = [.screenSharing, .rdp, .ssh]

    private static func label(_ kind: ProtocolKind) -> String {
        switch kind {
        case .screenSharing: String(localized: "画面共有で追加")
        case .ssh: String(localized: "SSH で追加")
        case .rdp: String(localized: "RDP で追加")
        }
    }

    private static func symbol(_ kind: ProtocolKind) -> String {
        switch kind {
        case .screenSharing: "macwindow"
        case .ssh: "terminal"
        case .rdp: "desktopcomputer"
        }
    }

    private func add(_ computer: NearbyComputers.Computer, _ kind: ProtocolKind) async {
        guard let service = computer.services[kind] else { return }
        resolving = "\(computer.name)-\(kind)"
        defer { resolving = nil }
        let resolved = await NearbyComputers.resolveHost(service)
        let host = resolved?.host ?? computer.name
        let port = resolved?.port ?? kind.defaultPort
        let configuration: ProtocolConfiguration = switch kind {
        case .rdp: .rdp(RDPConfiguration())
        case .ssh: .ssh(SSHConfiguration())
        case .screenSharing: .screenSharing(ScreenSharingConfiguration())
        }
        onAdd(ConnectionProfile(
            displayName: computer.name, endpoint: RemoteEndpoint(host: host, port: port), configuration: configuration))
    }
}
