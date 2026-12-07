import AppleAdapters
import AppleScreenSharing
import Foundation
import RemoteDesktopCore
import RemoteDesktopTransport
import SessionCore
import UIKit

/// A Mac's Screen Sharing, behind mRemote's `DesktopSession`
/// (docs/screen-sharing-design.md). The protocol is Marionette's
/// (`AppleScreenSharingBackend`); this adapts its session to mRemote's:
/// challenges for its prompts, the composite desktop for its displays, the
/// PCM ring for its sound and the plain-text clipboard for its pasteboard.
///
/// Marionette's session exists only while connected, so each attempt makes a
/// new one; this actor is the mRemote session across them.
@available(iOS 26.0, macCatalyst 26.0, *)
actor ScreenSharingRemoteSession: DesktopSession, AudioCapableSession, ClipboardCapableSession {
    nonisolated let id: SessionID
    nonisolated let profileID: ProfileID?
    nonisolated let frameStore = LatestDesktopFrameStore()
    nonisolated let cursorStore = RemoteCursorStore()
    nonisolated let audioStream = PCMAudioStream()
    nonisolated var audioSource: any RemoteAudioSource { audioStream }
    nonisolated var inputSink: any DesktopInputSink { sink }
    nonisolated let initialDesktopSize: (width: Int, height: Int)
    private nonisolated let sink: ScreenSharingInputSink
    private nonisolated let geometry = ScreenSharingGeometry()
    private nonisolated let compositor: ScreenSharingCompositor

    private let configuration: EffectiveConnectionConfiguration
    private let settings: ScreenSharingConfiguration
    private let credentials: any CredentialRepository
    private let logger = AppLog.logger(.app)

    private var machine = SessionStateMachine()
    private var continuations: [UUID: AsyncStream<SessionControlEvent>.Continuation] = [:]
    private(set) var pendingChallenge: SessionChallenge?
    private var challengeWaiter: (id: ChallengeID, continuation: CheckedContinuation<ChallengeResponse, Never>)?

    private var attempt: Task<Void, Never>?
    private var remote: (any RemoteDesktopCore.RemoteSession)?
    private var pumps: [Task<Void, Never>] = []
    private var displayPumps: [DisplayID: Task<Void, Never>] = [:]
    private var clipboard: (any ClipboardSync)?
    private var latestOffer: RemoteClipboardOffer?
    private(set) var remoteHasText = false

    private var storedPasswordTried = false
    private var storedCredentialWasRejected = false
    /// The size the surface wants a virtual display to be, in pixels.
    private var desiredSize: (width: Int, height: Int)?
    private var mode: RemoteDesktopCore.SessionMode?
    private var userEnded = false

    init(
        id: SessionID = SessionID(),
        configuration: EffectiveConnectionConfiguration,
        settings: ScreenSharingConfiguration,
        credentials: any CredentialRepository,
        desktopSize: (width: Int, height: Int)
    ) {
        self.id = id
        profileID = configuration.profileID
        self.configuration = configuration
        self.settings = settings
        self.credentials = credentials
        initialDesktopSize = desktopSize
        sink = ScreenSharingInputSink(geometry: geometry, keyboardLayout: configuration.keyboardLayout)
        compositor = ScreenSharingCompositor(store: frameStore, geometry: geometry, generation: SessionGeneration())
    }

    deinit {
        attempt?.cancel()
        for pump in pumps { pump.cancel() }
        for pump in displayPumps.values { pump.cancel() }
    }

    // MARK: RemoteSession

    var state: SessionCore.SessionState { machine.state }
    var generation: SessionGeneration { machine.generation }

    func controlEvents() -> AsyncStream<SessionControlEvent> {
        AsyncStream(bufferingPolicy: .bufferingNewest(32)) { continuation in
            let key = UUID()
            continuations[key] = continuation
            continuation.onTermination = { [weak self] _ in
                Task { await self?.removeContinuation(key) }
            }
        }
    }

    private func removeContinuation(_ key: UUID) {
        continuations[key] = nil
    }

    private func emit(_ event: SessionControlEvent) {
        for continuation in continuations.values { continuation.yield(event) }
    }

    private func move(to next: SessionCore.SessionState) {
        guard machine.transition(to: next) != nil else { return }
        if next == .connecting { compositor.setGeneration(machine.generation) }
        emit(.stateChanged(machine.state, generation: machine.generation))
    }

    func connect() async throws {
        guard machine.state == .idle || machine.state == .failed else { return }
        userEnded = false
        move(to: .connecting)
        let generation = machine.generation
        attempt = Task { await self.run(generation) }
    }

    func disconnect(reason: SessionCore.DisconnectReason) async {
        guard machine.state != .disconnected, machine.state != .idle else { return }
        userEnded = true
        answerPendingChallenge(.cancel)
        attempt?.cancel()
        move(to: .disconnecting)
        await tearDown()
        move(to: .disconnected)
        for continuation in continuations.values { continuation.finish() }
        continuations.removeAll()
    }

    func respond(to challengeID: ChallengeID, with response: ChallengeResponse) async throws {
        guard let waiter = challengeWaiter, waiter.id == challengeID else {
            throw StaleChallengeError(challengeID: challengeID)
        }
        answerPendingChallenge(response)
    }

    func setVisibility(_ visibility: SessionVisibility) async {
        // The Mac keeps sending; a session in the background is still a
        // session someone may come back to at once, as with RDP.
        if visibility == .background { audioStream.discardBacklog() }
    }

    // MARK: DesktopSession

    var supportsDynamicResolution: Bool {
        mode == .highPerformance && settings.displays == .fitDevice
            && remote?.capabilities.displayConfiguration.isAvailable == true
    }

    func requestDesktopSize(width: Int, height: Int) async {
        desiredSize = (width, height)
        guard supportsDynamicResolution, let configurator = remote?.capabilities.displayConfiguration.value else { return }
        do {
            try await configurator.setVirtualDisplays([Self.virtualDisplay(width: width, height: height, limits: configurator.limits)])
        } catch {
            logger.error("screen sharing: resizing the virtual display failed")
        }
    }

    /// Retina: half the pixels in points, within what the Mac allows.
    private static func virtualDisplay(
        width: Int, height: Int, limits: DisplayConfigurationLimits? = nil
    ) -> VirtualDisplayRequest {
        var points = PixelSize(width: max(1, width / 2), height: max(1, height / 2))
        if let limits {
            points.width = max(points.width, limits.minimumHiDPIPointSize.width)
            points.height = max(points.height, limits.minimumHiDPIPointSize.height)
            points.width = min(points.width, limits.maximumPixelSize.width / 2)
            points.height = min(points.height, limits.maximumPixelSize.height / 2)
        }
        // Even sizes: the Mac's encoder works in pairs of pixels.
        points.width -= points.width % 2
        points.height -= points.height % 2
        return VirtualDisplayRequest(pointSize: points, scale: 2, refreshRate: 60)
    }

    // MARK: Connecting

    private func run(_ generation: SessionGeneration) async {
        let modes: [RemoteDesktopCore.SessionMode] = switch settings.mode {
        case .automatic: [.highPerformance, .standard]
        case .highPerformance: [.highPerformance]
        case .standard: [.standard]
        }
        let transport = DirectTransportProvider(
            peer: Endpoint(host: configuration.endpoint.host, port: configuration.endpoint.port))
        let prompts = Prompts(session: self)
        var lastFailure: ConnectionFailure?
        for (index, mode) in modes.enumerated() {
            guard !Task.isCancelled, generation == machine.generation else { return }
            let request = ConnectionRequest(options: options(for: mode), transport: transport, prompts: prompts)
            do {
                let session = try await AppleScreenSharingBackend().connect(request)
                guard !Task.isCancelled, generation == machine.generation, !userEnded else {
                    await session.disconnect()
                    return
                }
                await adopt(session, mode: mode)
                return
            } catch {
                lastFailure = error
                let canFallBack: Bool = switch error {
                case .modeUnavailable, .busy, .unsupportedServer: true
                default: false
                }
                guard canFallBack, index + 1 < modes.count else { break }
                logger.info("screen sharing: \(String(describing: mode), privacy: .public) unavailable; trying the next mode")
            }
        }
        guard generation == machine.generation, !userEnded else { return }
        fail(with: lastFailure.map(Self.error) ?? .internalFailure(detail: "no mode to try"))
    }

    private func options(for mode: RemoteDesktopCore.SessionMode) -> SessionOptions {
        var options = SessionOptions(
            mode: .require(mode),
            quality: settings.quality == .full ? .full : .adaptive,
            controlMode: settings.observeOnly ? .observe : .control,
            wantsAudio: mode == .highPerformance && configuration.audioPlayback,
            wantsClipboard: configuration.clipboardPolicy != .disabled,
            clientName: "mRemote")
        if mode == .highPerformance, settings.displays == .fitDevice {
            let size = desiredSize ?? initialDesktopSize
            options.displays = .virtual([Self.virtualDisplay(width: size.width, height: size.height)])
        } else {
            options.displays = .physical(.all)
        }
        return options
    }

    private func adopt(_ session: any RemoteDesktopCore.RemoteSession, mode: RemoteDesktopCore.SessionMode) async {
        remote = session
        self.mode = mode
        storedCredentialWasRejected = false
        compositor.apply(session.layout)
        startDisplayPumps(for: session.layout, of: session)
        sink.setTarget(session.input)
        pumps.append(Task { [weak self] in
            for await event in session.events() {
                await self?.handle(event, from: session)
            }
        })
        pumps.append(Task { [weak self] in
            for await state in session.cursor() {
                self?.applyCursor(state)
            }
        })
        await adoptCapabilities(session.capabilities, of: session)
        if settings.curtain, mode == .standard, let curtain = session.capabilities.curtain.value {
            try? await curtain.setCurtained(true, note: String(localized: "このMacはリモートで使用中です。"))
        }
        logger.info("screen sharing: connected (\(String(describing: mode), privacy: .public))")
        move(to: .connected)
    }

    private func handle(_ event: SessionEvent, from session: any RemoteDesktopCore.RemoteSession) async {
        guard session === remote else { return }
        switch event {
        case .layoutChanged(let layout):
            compositor.apply(layout)
            startDisplayPumps(for: layout, of: session)
        case .capabilitiesChanged(let capabilities):
            await adoptCapabilities(capabilities, of: session)
        case .stateChanged(.disconnected(let reason)):
            await ended(reason)
        case .stateChanged, .notice:
            break
        }
    }

    private func startDisplayPumps(for layout: DesktopLayout, of session: any RemoteDesktopCore.RemoteSession) {
        let live = Set(layout.displays.map(\.id))
        for (display, pump) in displayPumps where !live.contains(display) {
            pump.cancel()
            displayPumps[display] = nil
        }
        for display in live where displayPumps[display] == nil {
            let compositor = self.compositor
            displayPumps[display] = Task.detached {
                for await frame in session.frames(for: display) {
                    compositor.receive(frame)
                }
            }
        }
    }

    private nonisolated func applyCursor(_ state: CursorState) {
        guard state.isVisible else {
            cursorStore.submit(.hidden)
            return
        }
        // The Mac draws its pointer into the picture in some modes.
        guard !state.isCompositedInFrames, let image = state.image else {
            cursorStore.submit(state.isCompositedInFrames ? .hidden : .systemDefault)
            return
        }
        let shape = image.bgraPixels.withUnsafeBytes { bytes in
            RemoteCursorImage(
                straightBGRA: bytes, width: image.pixelSize.width, height: image.pixelSize.height,
                sourceBytesPerRow: image.pixelSize.width * 4,
                hotspotX: min(max(0, Int(image.hotspot.x)), image.pixelSize.width - 1),
                hotspotY: min(max(0, Int(image.hotspot.y)), image.pixelSize.height - 1))
        }
        cursorStore.submit(shape.map(RemoteCursor.shape) ?? .systemDefault)
    }

    private func adoptCapabilities(_ capabilities: SessionCapabilities, of session: any RemoteDesktopCore.RemoteSession) async {
        if clipboard == nil, configuration.clipboardPolicy != .disabled, let sync = capabilities.clipboard.value {
            clipboard = sync
            pumps.append(Task { [weak self] in
                for await offer in sync.remoteOffers() {
                    await self?.remoteOffered(offer)
                }
            })
        }
        if configuration.audioPlayback, let audio = capabilities.audio.value, audioPump == nil {
            let stream = audioStream
            audioPump = Task.detached {
                for await chunk in audio.chunks() {
                    Self.play(chunk, into: stream)
                }
            }
        }
    }

    private var audioPump: Task<Void, Never>?

    /// Float32 interleaved in, Int16 interleaved out: the ring's format.
    private nonisolated static func play(_ chunk: AudioChunk, into stream: PCMAudioStream) {
        let samples = chunk.samples.count / MemoryLayout<Float32>.size
        guard samples > 0, chunk.channelCount > 0 else { return }
        var pcm = [Int16](repeating: 0, count: samples)
        chunk.samples.withUnsafeBytes { raw in
            let floats = raw.bindMemory(to: Float32.self)
            for index in 0..<samples {
                pcm[index] = Int16(max(-1, min(1, floats[index])) * Float32(Int16.max))
            }
        }
        pcm.withUnsafeBytes { bytes in
            _ = stream.push(bytes, sampleRate: chunk.sampleRate, channels: chunk.channelCount)
        }
    }

    private func remoteOffered(_ offer: RemoteClipboardOffer) {
        latestOffer = offer
        let hasText = offer.typeIdentifiers.contains { $0.contains("text") }
        remoteHasText = hasText
        emit(.clipboardChanged(hasRemoteText: hasText))
    }

    /// The Mac's session ended: by the network, or on purpose.
    private func ended(_ reason: RemoteDesktopCore.DisconnectReason) async {
        guard !userEnded else { return }
        await tearDown()
        switch reason {
        case .userInitiated:
            break
        case .remoteClosed:
            emit(.endedByServer(.disconnectedOnServer))
            fail(with: .userCancelled)
        case .connectionLost(let detail):
            fail(with: .protocolFailure(detail: detail))
        case .mediaStalled(let cause):
            fail(with: .protocolFailure(detail: "media stalled: \(cause)"))
        case .protocolViolation(let detail):
            fail(with: .protocolFailure(detail: detail))
        }
    }

    private func fail(with error: RemoteSessionError) {
        if machine.state == .connected || machine.state == .connecting || machine.state == .awaitingUser {
            if machine.state == .awaitingUser { machine.transition(to: .connecting) }
            emit(.error(error))
            move(to: .failed)
        }
    }

    private func tearDown() async {
        sink.setTarget(nil)
        for pump in pumps { pump.cancel() }
        pumps.removeAll()
        audioPump?.cancel()
        audioPump = nil
        for pump in displayPumps.values { pump.cancel() }
        displayPumps.removeAll()
        clipboard = nil
        latestOffer = nil
        remoteHasText = false
        let session = remote
        remote = nil
        mode = nil
        await session?.disconnect()
    }

    private static func error(_ failure: ConnectionFailure) -> RemoteSessionError {
        switch failure {
        case .unreachable: .connectionRefused
        case .timedOut: .connectionTimedOut
        case .authenticationFailed: .authenticationFailed
        case .permissionDenied: .accountRestricted
        case .hostKeyRejected: .hostKeyRejected
        case .localNetworkDenied: .networkUnreachable
        case .tunnelFailed(let detail): .protocolFailure(detail: detail)
        case .unsupportedServer, .otherProtocol: .securityNegotiationFailed
        case .modeUnavailable(let mode, let reason):
            .internalFailure(detail: "\(mode) unavailable: \(reason)")
        case .busy(let detail): .protocolFailure(detail: detail)
        case .protocolViolation(let detail): .protocolFailure(detail: detail)
        case .serverNotAuthenticated, .identityUnverifiable, .notEncrypted: .certificateRejected
        case .cancelled: .userCancelled
        }
    }

    // MARK: Prompts

    /// Marionette asks one question at a time and waits for the answer.
    private struct Prompts: PromptHandler {
        let session: ScreenSharingRemoteSession
        func resolve(_ prompt: SessionPrompt) async -> PromptResponse {
            await session.resolve(prompt)
        }
    }

    fileprivate func resolve(_ prompt: SessionPrompt) async -> PromptResponse {
        switch prompt {
        case .credentials(let request):
            if request.attempt > 1 || request.previousFailure != nil {
                storedCredentialWasRejected = storedPasswordTried || storedCredentialWasRejected
            }
            let username = configuration.account.username ?? request.suggestedUsername ?? ""
            if !storedPasswordTried, !storedCredentialWasRejected, !username.isEmpty,
               let reference = configuration.account.credentialReference,
               let stored = try? credentials.password(for: reference) {
                storedPasswordTried = true
                return .credentials(username: username, password: stored)
            }
            let response = await ask(.credential(CredentialChallenge(
                generation: machine.generation, host: configuration.endpoint.host,
                username: username.isEmpty ? nil : username,
                storedCredentialWasRejected: storedCredentialWasRejected)))
            guard case let .credential(username, _, password, _) = response else { return .cancel }
            return .credentials(username: username, password: password)

        case .sessionSelect(let request):
            let offered = request.choices.map { $0 == .askToShareConsole ? MacSessionChoice.shareScreen : .ownSession }
            let preset: MacSessionChoice? = switch settings.sessionChoice {
            case .ask: nil
            case .shareScreen: .shareScreen
            case .ownSession: .ownSession
            }
            if let preset, offered.contains(preset), !request.previousRequestDeclined {
                return .sessionChoice(preset == .shareScreen ? .askToShareConsole : .logInAsSelf)
            }
            let response = await ask(.macSession(MacSessionChallenge(
                generation: machine.generation, host: configuration.endpoint.host,
                consoleUser: request.consoleUser, choices: offered,
                previousRequestDeclined: request.previousRequestDeclined)))
            guard case .macSession(let choice) = response else { return .cancel }
            return .sessionChoice(choice == .shareScreen ? .askToShareConsole : .logInAsSelf)

        case .hostKey, .keyPassphrase, .keyboardInteractive:
            // SSH tunnels only, which this session does not open.
            return .cancel
        }
    }

    private func ask(_ challenge: SessionChallenge) async -> ChallengeResponse {
        answerPendingChallenge(.cancel)
        pendingChallenge = challenge
        move(to: .awaitingUser)
        emit(.userActionRequired(challenge))
        let response = await withCheckedContinuation { continuation in
            challengeWaiter = (challenge.id, continuation)
        }
        if machine.state == .awaitingUser { move(to: .connecting) }
        return response
    }

    private func answerPendingChallenge(_ response: ChallengeResponse) {
        guard let waiter = challengeWaiter else { return }
        challengeWaiter = nil
        pendingChallenge = nil
        waiter.continuation.resume(returning: response)
    }

    // MARK: Clipboard

    func offerClipboardText(_ text: String) async throws {
        guard let clipboard else { throw ClipboardTransferError.unavailable }
        do {
            try await clipboard.sendToRemote([ClipboardItem(text: text)])
        } catch {
            throw ClipboardTransferError.failed
        }
    }

    func fetchRemoteClipboardText() async throws -> String {
        guard let offer = latestOffer else { throw ClipboardTransferError.nothingToCopy }
        let items: [ClipboardItem]
        do {
            items = try await offer.load()
        } catch {
            throw ClipboardTransferError.failed
        }
        guard let text = items.lazy.compactMap(\.text).first else { throw ClipboardTransferError.nothingToCopy }
        return text
    }
}

/// Registers Screen Sharing with the registry where the system can run it.
@available(iOS 26.0, macCatalyst 26.0, *)
struct ScreenSharingSessionFactory: RemoteSessionFactory {
    let protocolKind: ProtocolKind = .screenSharing
    let credentials: any CredentialRepository

    func makeSession(configuration: EffectiveConnectionConfiguration) async throws -> any SessionCore.RemoteSession {
        let settings = configuration.screenSharing ?? ScreenSharingConfiguration()
        let size = await MainActor.run { ScreenSharingSessionFactory.screenPixels() }
        return ScreenSharingRemoteSession(
            configuration: configuration, settings: settings, credentials: credentials, desktopSize: size)
    }

    /// Until the surface says how large it is: this device's screen.
    @MainActor
    static func screenPixels() -> (width: Int, height: Int) {
        #if targetEnvironment(macCatalyst)
        return (2_880, 1_800)
        #else
        let screen = UIScreen.main
        let bounds = screen.nativeBounds.size
        // nativeBounds is portrait; the desktop is usually wide.
        return (Int(max(bounds.width, bounds.height)), Int(min(bounds.width, bounds.height)))
        #endif
    }
}
