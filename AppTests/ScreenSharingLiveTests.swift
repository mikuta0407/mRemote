import XCTest
import ImageIO
import AppleAdapters
import SessionCore
@testable import mRemote

/// Against a real Mac with Screen Sharing on: the test VM
/// (docs/screen-sharing-design.md). Skipped unless
/// TEST_RUNNER_MREMOTE_ARD_HOST, _USER and _PASSWORD are set.
@available(iOS 26.0, macCatalyst 26.0, *)
final class ScreenSharingLiveTests: XCTestCase {
    private final class Passwords: CredentialRepository, @unchecked Sendable {
        var stored: [CredentialReference: String] = [:]
        func password(for reference: CredentialReference) throws -> String? { stored[reference] }
        func store(password: String, for reference: CredentialReference) throws { stored[reference] = password }
        func delete(_ reference: CredentialReference) throws { stored[reference] = nil }
    }

    private final class Errors: @unchecked Sendable {
        var values: [RemoteSessionError] = []
    }

    private func makeSession(
        mode: ScreenSharingConfiguration.Mode, savedPassword: String? = nil
    ) throws -> ScreenSharingRemoteSession {
        let environment = ProcessInfo.processInfo.environment
        guard let host = environment["MREMOTE_ARD_HOST"], let user = environment["MREMOTE_ARD_USER"],
              let password = environment["MREMOTE_ARD_PASSWORD"] else {
            throw XCTSkip("no test Mac configured")
        }
        let reference = CredentialReference()
        let passwords = Passwords()
        passwords.stored[reference] = savedPassword ?? password
        let settings = ScreenSharingConfiguration(mode: mode)
        let profile = ConnectionProfile(
            displayName: "test mac", endpoint: RemoteEndpoint(host: host, port: 5900),
            account: RemoteAccount(username: user, credentialReference: reference),
            configuration: .screenSharing(settings))
        let configuration = EffectiveProfileResolver().resolve(profile: profile, globalSettings: GlobalSettings())
        return ScreenSharingRemoteSession(
            configuration: configuration, settings: settings, credentials: passwords,
            desktopSize: (1_600, 1_000))
    }

    private func waitFor(
        _ session: ScreenSharingRemoteSession, timeout: TimeInterval = 60,
        until predicate: @escaping @Sendable (SessionState) -> Bool
    ) async -> SessionState {
        let deadline = Date().addingTimeInterval(timeout)
        while Date() < deadline {
            let state = await session.state
            if predicate(state) { return state }
            try? await Task.sleep(for: .milliseconds(50))
        }
        return await session.state
    }

    private func connectAndSeeAFrame(_ mode: ScreenSharingConfiguration.Mode) async throws {
        let session = try makeSession(mode: mode)
        let errors = Errors()
        let stream = await session.controlEvents()
        let observer = Task {
            for await event in stream {
                if case .error(let error) = event { errors.values.append(error) }
            }
        }
        defer { observer.cancel() }

        try await session.connect()
        let state = await waitFor(session) { $0 == .connected || $0 == .failed || $0 == .awaitingUser }
        XCTAssertEqual(state, .connected, "errors: \(errors.values)")
        guard state == .connected else { return }

        let deadline = Date().addingTimeInterval(20)
        var frame: DesktopFrame?
        while frame == nil, Date() < deadline {
            frame = session.frameStore.consume()
            if frame == nil { try await Task.sleep(for: .milliseconds(100)) }
        }
        let picture = try XCTUnwrap(frame, "a frame within 20 s")
        XCTAssertGreaterThan(picture.width, 0)
        let bytes = picture.surface?.copyPixels()?.data ?? picture.pixels
        XCTAssertTrue(bytes.enumerated().contains { $0.offset % 4 != 3 && $0.element != 0 }, "not all black")
        let report = await session.statusReport
        print("screen sharing live: \(mode) -> \(report)")

        // Typing and a click reach the Mac without ending the session.
        session.inputSink.send(PointerInput.move(PixelPoint(x: 100, y: 100)))
        session.inputSink.send(KeyboardInput(usage: 0x04, transition: .down))
        session.inputSink.send(KeyboardInput(usage: 0x04, transition: .up))
        try await Task.sleep(for: .seconds(1))
        let after = await session.state
        XCTAssertEqual(after, .connected)

        await session.disconnect(reason: .userRequested)
        let ended = await session.state
        XCTAssertEqual(ended, .disconnected)
    }

    /// A saved password the Mac refuses is not tried again: the user is
    /// asked, and the session carries on with the answer.
    func testARefusedSavedPasswordAsksAndTheAnswerConnects() async throws {
        let password = ProcessInfo.processInfo.environment["MREMOTE_ARD_PASSWORD"] ?? ""
        let session = try makeSession(mode: .standard, savedPassword: "wrong-password")
        try await session.connect()
        let asked = await waitFor(session) { $0 == .awaitingUser || $0 == .failed || $0 == .connected }
        XCTAssertEqual(asked, .awaitingUser)
        guard case .credential(let challenge)? = await session.pendingChallenge else {
            return XCTFail("expected a password prompt")
        }
        XCTAssertTrue(challenge.storedCredentialWasRejected)
        try await session.respond(to: challenge.id, with: .credential(
            username: challenge.username ?? "", domain: nil, password: password, save: false))
        let state = await waitFor(session) { $0 == .connected || $0 == .failed }
        XCTAssertEqual(state, .connected)
        await session.disconnect(reason: .userRequested)
    }

    func testStandardModeShowsTheMac() async throws {
        try await connectAndSeeAFrame(.standard)
    }

    func testAutomaticModeConnects() async throws {
        try await connectAndSeeAFrame(.automatic)
    }

    /// Kana, then Eisu, with a picture after each for the menu bar's input
    /// source (MREMOTE_ARD_JIS_PROBE: the folder for the pictures). Checked
    /// on 2026-12-07 against macOS 27.0.1: あ after Kana, A after Eisu.
    func testEisuAndKanaSwitchTheMacsInputSource() async throws {
        guard ProcessInfo.processInfo.environment["MREMOTE_ARD_JIS_PROBE"] != nil else {
            throw XCTSkip("read from outside the Simulator")
        }
        let session = try makeSession(mode: .highPerformance)
        try await session.connect()
        let state = await waitFor(session) { $0 == .connected || $0 == .failed }
        XCTAssertEqual(state, .connected)
        try await Task.sleep(for: .seconds(3))
        let shots = ProcessInfo.processInfo.environment["MREMOTE_ARD_JIS_PROBE"]!
        var latest: DesktopFrame?
        func snapshot(_ name: String) {
            while let frame = session.frameStore.consume() { latest = frame }
            guard let frame = latest ?? session.frameStore.latestSurface else { return }
            Self.writePNG(frame, to: URL(fileURLWithPath: shots).appendingPathComponent("\(name).png"))
        }
        func press(_ usage: UInt16) {
            session.inputSink.send(KeyboardInput(usage: usage, transition: .down))
            session.inputSink.send(KeyboardInput(usage: usage, transition: .up))
        }
        // Out of the lock screen's password field, where only ABC types.
        let field = PixelPoint(x: 800, y: 905)
        session.inputSink.send(PointerInput.move(field))
        session.inputSink.send(PointerInput.button(.left, .down, at: field))
        session.inputSink.send(PointerInput.button(.left, .up, at: field))
        try await Task.sleep(for: .milliseconds(500))
        for character in "rdptest1" {
            let usage: UInt16 = character.isNumber
                ? (character == "0" ? 0x27 : 0x1E + UInt16(String(character))! - 1)
                : 0x04 + UInt16(character.asciiValue! - Character("a").asciiValue!)
            press(usage)
        }
        press(0x28)
        try await Task.sleep(for: .seconds(5))
        snapshot("0-start")
        print("jis probe: ctrl-space")
        session.inputSink.send(KeyboardInput(usage: 0xE0, transition: .down))
        press(0x2C)
        session.inputSink.send(KeyboardInput(usage: 0xE0, transition: .up))
        try await Task.sleep(for: .seconds(4))
        snapshot("0-ctrl-space")
        print("jis probe: kana")
        press(0x90)
        try await Task.sleep(for: .seconds(4))
        snapshot("1-kana")
        print("jis probe: eisu")
        press(0x91)
        try await Task.sleep(for: .seconds(4))
        snapshot("2-eisu")
        await session.disconnect(reason: .userRequested)
    }

    private static func writePNG(_ frame: DesktopFrame, to url: URL) {
        let copied = frame.surface?.copyPixels()
        let provider = CGDataProvider(data: (copied?.data ?? frame.pixels) as CFData)!
        let image = CGImage(
            width: frame.width, height: frame.height, bitsPerComponent: 8, bitsPerPixel: 32,
            bytesPerRow: copied?.bytesPerRow ?? frame.bytesPerRow, space: CGColorSpaceCreateDeviceRGB(),
            bitmapInfo: CGBitmapInfo(rawValue: CGImageAlphaInfo.noneSkipFirst.rawValue | CGBitmapInfo.byteOrder32Little.rawValue),
            provider: provider, decode: nil, shouldInterpolate: false, intent: .defaultIntent)!
        let destination = CGImageDestinationCreateWithURL(url as CFURL, "public.png" as CFString, 1, nil)!
        CGImageDestinationAddImage(destination, image, nil)
        CGImageDestinationFinalize(destination)
    }
}
