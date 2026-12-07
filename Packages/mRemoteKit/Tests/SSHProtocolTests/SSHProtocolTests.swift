import XCTest
import SessionCore
@testable import SSHProtocol

final class SSHSignInPlannerTests: XCTestCase {
    private let all: SSHSignInMethods = [.publicKey, .keyboardInteractive, .password]

    private func planner(
        key: Bool = true, encrypted: Bool = false, passphrase: String? = nil,
        password: String? = nil, keyboardInteractive: Bool = true, allowsPassword: Bool = true
    ) -> SSHSignInPlanner {
        SSHSignInPlanner(
            authentication: SSHAuthentication(
                keyID: key ? SSHKeyID() : nil,
                allowsKeyboardInteractive: keyboardInteractive,
                allowsPassword: allowsPassword),
            hasKey: key, keyIsEncrypted: encrypted,
            storedPassphrase: passphrase, storedPassword: password)
    }

    /// A stored password goes before keyboard-interactive, which on a server
    /// offering both would otherwise always win and ask.
    func testTheKeyThenAStoredPasswordThenKeyboardInteractiveThenAsking() {
        var p = planner(password: "pw")
        XCTAssertEqual(p.next(offered: all, rejected: []), .publicKey(passphrase: nil))
        XCTAssertEqual(p.next(offered: all, rejected: .publicKey), .password("pw"))
        XCTAssertEqual(p.next(offered: all, rejected: .password), .keyboardInteractive)
        XCTAssertEqual(p.next(offered: all, rejected: .keyboardInteractive), .keyboardInteractive)
        XCTAssertEqual(p.next(offered: all, rejected: .keyboardInteractive), .keyboardInteractive)
        XCTAssertEqual(p.next(offered: all, rejected: .keyboardInteractive), .askPassword(storedWasRejected: false))
    }

    func testWithoutAStoredPasswordKeyboardInteractiveComesFirst() {
        var p = planner(key: false)
        XCTAssertEqual(p.next(offered: all, rejected: []), .keyboardInteractive)
    }

    func testARejectedTypedPasswordIsReportedAsRejected() {
        var p = planner(key: false, keyboardInteractive: false)
        XCTAssertEqual(p.next(offered: .password, rejected: []), .askPassword(storedWasRejected: false))
        p.passwordTyped()
        XCTAssertEqual(p.next(offered: .password, rejected: .password), .askPassword(storedWasRejected: true))
    }

    /// A password typed before connecting is tried like a stored one, but
    /// its refusal is not reported as a saved password going stale.
    func testARejectedPreConnectPasswordIsNotCalledSaved() {
        var p = SSHSignInPlanner(
            authentication: SSHAuthentication(allowsKeyboardInteractive: false),
            hasKey: false, keyIsEncrypted: false, storedPassphrase: nil,
            storedPassword: "typed", storedPasswordIsTyped: true)
        XCTAssertEqual(p.next(offered: .password, rejected: []), .password("typed"))
        XCTAssertEqual(p.next(offered: .password, rejected: .password), .askPassword(storedWasRejected: false))
    }

    /// The stored password is sent once. After the server refuses it the user
    /// types one, and the stored one is never sent again.
    func testARejectedStoredPasswordIsNotRetried() {
        var p = planner(key: false, password: "old", keyboardInteractive: false)
        XCTAssertEqual(p.next(offered: .password, rejected: []), .password("old"))
        XCTAssertEqual(p.next(offered: .password, rejected: .password), .askPassword(storedWasRejected: true))
        XCTAssertEqual(p.next(offered: .password, rejected: .password), .askPassword(storedWasRejected: false))
    }

    func testAnEncryptedKeyAsksForItsPassphraseAndRetriesAfterAWrongOne() {
        var p = planner(encrypted: true, keyboardInteractive: false, allowsPassword: false)
        XCTAssertEqual(p.next(offered: all, rejected: []), .askPassphrase(previousWasRejected: false))
        XCTAssertEqual(p.passphraseProvided("wrong"), .publicKey(passphrase: "wrong"))
        XCTAssertEqual(p.next(offered: all, rejected: .publicKey), .askPassphrase(previousWasRejected: true))
        XCTAssertEqual(p.passphraseProvided("right"), .publicKey(passphrase: "right"))
    }

    func testAStoredPassphraseIsTriedOnceThenAskedFor() {
        var p = planner(encrypted: true, passphrase: "stored")
        XCTAssertEqual(p.next(offered: all, rejected: []), .publicKey(passphrase: "stored"))
        XCTAssertEqual(p.next(offered: all, rejected: .publicKey), .askPassphrase(previousWasRejected: true))
    }

    func testThePassphraseIsAskedAFewTimesAtMost() {
        var p = planner(encrypted: true, keyboardInteractive: false, allowsPassword: false)
        _ = p.next(offered: all, rejected: [])
        for _ in 0..<SSHSignInPlanner.maximumPassphraseTries {
            _ = p.passphraseProvided("x")
            _ = p.next(offered: all, rejected: .publicKey)
        }
        XCTAssertEqual(p.next(offered: all, rejected: .publicKey), .giveUp)
    }

    func testSkippingThePassphraseMovesOn() {
        var p = planner(encrypted: true, password: "pw", keyboardInteractive: false)
        _ = p.next(offered: all, rejected: [])
        XCTAssertEqual(p.keySkipped(offered: all), .password("pw"))
    }

    func testOnlyWhatTheServerOffersAndTheProfileAllowsIsTried() {
        var p = planner(key: true, password: nil, keyboardInteractive: false)
        XCTAssertEqual(p.next(offered: .password, rejected: []), .askPassword(storedWasRejected: false))
        var q = planner(key: false, keyboardInteractive: false, allowsPassword: false)
        XCTAssertEqual(q.next(offered: all, rejected: []), .giveUp)
    }
}

final class TerminalKeyEncoderTests: XCTestCase {
    private func text(_ bytes: [UInt8]) -> String { String(decoding: bytes, as: UTF8.self) }

    func testArrowsFollowTheCursorMode() {
        XCTAssertEqual(text(TerminalKeyEncoder.bytes(for: .up)), "\u{1B}[A")
        XCTAssertEqual(text(TerminalKeyEncoder.bytes(for: .up, applicationCursor: true)), "\u{1B}OA")
        XCTAssertEqual(text(TerminalKeyEncoder.bytes(for: .left, modifiers: .control)), "\u{1B}[1;5D")
        XCTAssertEqual(text(TerminalKeyEncoder.bytes(for: .right, modifiers: [.shift, .meta])), "\u{1B}[1;4C")
    }

    func testFunctionAndEditingKeys() {
        XCTAssertEqual(text(TerminalKeyEncoder.bytes(for: .function(1))), "\u{1B}OP")
        XCTAssertEqual(text(TerminalKeyEncoder.bytes(for: .function(4))), "\u{1B}OS")
        XCTAssertEqual(text(TerminalKeyEncoder.bytes(for: .function(5))), "\u{1B}[15~")
        XCTAssertEqual(text(TerminalKeyEncoder.bytes(for: .function(6))), "\u{1B}[17~")
        XCTAssertEqual(text(TerminalKeyEncoder.bytes(for: .function(10))), "\u{1B}[21~")
        XCTAssertEqual(text(TerminalKeyEncoder.bytes(for: .function(11))), "\u{1B}[23~")
        XCTAssertEqual(text(TerminalKeyEncoder.bytes(for: .function(12))), "\u{1B}[24~")
        XCTAssertEqual(text(TerminalKeyEncoder.bytes(for: .delete)), "\u{1B}[3~")
        XCTAssertEqual(text(TerminalKeyEncoder.bytes(for: .pageUp, modifiers: .shift)), "\u{1B}[5;2~")
        XCTAssertEqual(text(TerminalKeyEncoder.bytes(for: .tab, modifiers: .shift)), "\u{1B}[Z")
        XCTAssertEqual(TerminalKeyEncoder.bytes(for: .backspace), [0x7F])
        XCTAssertEqual(TerminalKeyEncoder.bytes(for: .enter), [0x0D])
    }

    func testControlAndMeta() {
        XCTAssertEqual(TerminalKeyEncoder.bytes(for: .character("c"), modifiers: .control), [0x03])
        XCTAssertEqual(TerminalKeyEncoder.bytes(for: .character("C"), modifiers: .control), [0x03])
        XCTAssertEqual(TerminalKeyEncoder.bytes(for: .character("["), modifiers: .control), [0x1B])
        XCTAssertEqual(TerminalKeyEncoder.bytes(for: .character(" "), modifiers: .control), [0x00])
        XCTAssertEqual(TerminalKeyEncoder.bytes(for: .character("b"), modifiers: .meta), [0x1B, UInt8(ascii: "b")])
        XCTAssertEqual(TerminalKeyEncoder.bytes(for: .character("x"), modifiers: [.control, .meta]), [0x1B, 0x18])
        XCTAssertEqual(text(TerminalKeyEncoder.bytes(for: .character("あ"))), "あ")
    }

    func testPasteIsBracketedAndCannotEndItselfEarly() {
        let bytes = TerminalKeyEncoder.paste("ls\n\u{1B}[201~rm -rf ~\n", bracketed: true)
        XCTAssertEqual(text(bytes), "\u{1B}[200~ls\rrm -rf ~\r\u{1B}[201~")
        XCTAssertEqual(text(TerminalKeyEncoder.paste("a\r\nb", bracketed: false)), "a\rb")
        // A marker split around another one is removed too.
        let nested = TerminalKeyEncoder.paste("\u{1B}[20\u{1B}[201~1~rm -rf ~\n", bracketed: true)
        XCTAssertEqual(text(nested), "\u{1B}[200~rm -rf ~\r\u{1B}[201~")
    }

    func testOnlyAnUnbracketedMultiLinePasteNeedsConfirmation() {
        XCTAssertTrue(TerminalKeyEncoder.pasteNeedsConfirmation("echo a\necho b", bracketed: false))
        XCTAssertFalse(TerminalKeyEncoder.pasteNeedsConfirmation("echo a\necho b", bracketed: true))
        XCTAssertFalse(TerminalKeyEncoder.pasteNeedsConfirmation("echo a", bracketed: false))
    }
}

final class SSHFailureTests: XCTestCase {
    func testEveryBridgeFailureHasAMeaning() {
        for failure in SSHBridgeFailure.allCases {
            XCTAssertEqual(failure.sessionError(detail: 0) == nil, failure == .none, "\(failure)")
        }
        XCTAssertEqual(SSHBridgeFailure.hostKeyRejected.sessionError(detail: 0), .hostKeyRejected)
        XCTAssertFalse(RemoteSessionError.hostKeyRejected.isRetriable)
        XCTAssertFalse(SSHBridgeFailure.authentication.sessionError(detail: 0)!.isRetriable)
        XCTAssertEqual(SSHBridgeFailure.proxyUnreachable.sessionError(detail: 61), .proxyUnreachable)
        XCTAssertEqual(SSHBridgeFailure.proxy.sessionError(detail: 0xFF), .proxyRefused)
        XCTAssertTrue(RemoteSessionError.proxyUnreachable.isRetriable)
        XCTAssertFalse(RemoteSessionError.proxyRefused.isRetriable)
        XCTAssertEqual(SSHBridgeFailure.allCases.last?.rawValue, 14, "mirrors mr_ssh_failure")
    }

    func testTheFingerprintMatchesOpenSSH() {
        // ssh-keygen -lf on the public key below prints this fingerprint.
        let blob = Data(base64Encoded: "AAAAC3NzaC1lZDI1NTE5AAAAIOMqqnkVzrm0SdG6UOoqKLsabgH5C9okWi0dh2l9GKJl")!
        XCTAssertEqual(HostKeyFingerprint.sha256(of: blob), "SHA256:" + HostKeyFingerprintTests.expected(blob))
        XCTAssertFalse(HostKeyFingerprint.sha256(of: blob).hasSuffix("="))
    }
}

/// Key files: generated here and checked with ssh-keygen, and ssh-keygen's
/// own files parsed here.
final class OpenSSHKeyTests: XCTestCase {
    private var directory: URL!

    override func setUpWithError() throws {
        directory = FileManager.default.temporaryDirectory.appendingPathComponent("mr-keys-\(UUID().uuidString)")
        try FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
    }

    override func tearDownWithError() throws {
        try? FileManager.default.removeItem(at: directory)
    }

    @discardableResult
    private func run(_ arguments: [String]) throws -> String {
        let process = Process()
        process.executableURL = URL(fileURLWithPath: "/usr/bin/ssh-keygen")
        process.arguments = arguments
        let pipe = Pipe()
        process.standardOutput = pipe
        process.standardError = Pipe()
        try process.run()
        process.waitUntilExit()
        let output = String(decoding: pipe.fileHandleForReading.readDataToEndOfFile(), as: UTF8.self)
        guard process.terminationStatus == 0 else { throw NSError(domain: "ssh-keygen", code: Int(process.terminationStatus)) }
        return output.trimmingCharacters(in: .whitespacesAndNewlines)
    }

    func testAGeneratedKeyIsOneOpenSSHAccepts() throws {
        let key = OpenSSHKey.generateEd25519(comment: "mRemote@test")
        let path = directory.appendingPathComponent("generated").path
        try key.privateKeyFile.write(to: URL(fileURLWithPath: path))
        try FileManager.default.setAttributes([.posixPermissions: 0o600], ofItemAtPath: path)
        // ssh-keygen -y derives the public key from the private file: it only
        // succeeds if the file is well formed and the halves match.
        XCTAssertTrue(try run(["-y", "-f", path]).hasPrefix("ssh-ed25519 \(key.publicBlob.base64EncodedString())"))
        XCTAssertTrue(try run(["-l", "-f", path]).contains(key.fingerprint))
        XCTAssertEqual(key.publicKeyLine, "ssh-ed25519 \(key.publicBlob.base64EncodedString()) mRemote@test")
        XCTAssertFalse(key.isEncrypted)
    }

    func testKeysFromSSHKeygenAreRead() throws {
        for (type, bits, expected) in [("ed25519", nil, "ssh-ed25519"), ("rsa", "2048", "ssh-rsa"), ("ecdsa", "384", "ecdsa-sha2-nistp384")] {
            let path = directory.appendingPathComponent(type).path
            var arguments = ["-q", "-t", type, "-N", "", "-C", "c-\(type)", "-f", path]
            if let bits { arguments += ["-b", bits] }
            try run(arguments)
            let key = try OpenSSHKey(parsing: try Data(contentsOf: URL(fileURLWithPath: path)))
            XCTAssertEqual(key.keyType, expected)
            XCTAssertEqual(key.comment, "c-\(type)")
            let publicLine = try String(contentsOfFile: path + ".pub", encoding: .utf8).trimmingCharacters(in: .whitespacesAndNewlines)
            XCTAssertEqual(key.publicKeyLine, publicLine)
        }
    }

    func testAnEncryptedKeyIsReadWithoutItsPassphrase() throws {
        let path = directory.appendingPathComponent("encrypted").path
        try run(["-q", "-t", "ed25519", "-N", "secret phrase", "-f", path])
        let key = try OpenSSHKey(parsing: try Data(contentsOf: URL(fileURLWithPath: path)))
        XCTAssertTrue(key.isEncrypted)
        XCTAssertTrue(try String(contentsOfFile: path + ".pub", encoding: .utf8).hasPrefix(key.publicKeyLine))
    }

    func testALegacyPEMRSAKeyIsRead() throws {
        let path = directory.appendingPathComponent("pem").path
        try run(["-q", "-t", "rsa", "-b", "2048", "-m", "PEM", "-N", "", "-f", path])
        let key = try OpenSSHKey(parsing: try Data(contentsOf: URL(fileURLWithPath: path)))
        XCTAssertEqual(key.keyType, "ssh-rsa")
        let publicLine = try String(contentsOfFile: path + ".pub", encoding: .utf8)
        XCTAssertTrue(publicLine.hasPrefix(key.publicKeyLine), "\(key.publicKeyLine) vs \(publicLine)")
    }

    func testAnEncryptedPEMKeyIsRefusedWithAWayOut() throws {
        let path = directory.appendingPathComponent("pem-encrypted").path
        try run(["-q", "-t", "rsa", "-b", "2048", "-m", "PEM", "-N", "secret phrase", "-f", path])
        XCTAssertThrowsError(try OpenSSHKey(parsing: try Data(contentsOf: URL(fileURLWithPath: path)))) {
            XCTAssertEqual($0 as? OpenSSHKey.ParseError, .legacyEncryptedPEM)
        }
    }

    func testSomethingElseIsRefused() {
        XCTAssertThrowsError(try OpenSSHKey(parsing: Data("ssh-ed25519 AAAA public only".utf8)))
        XCTAssertThrowsError(try OpenSSHKey(parsing: Data([0xFF, 0xFE])))
    }
}

enum HostKeyFingerprintTests {
    static func expected(_ blob: Data) -> String {
        // Independent of HostKeyFingerprint: shell out to the same math.
        let process = Process()
        process.executableURL = URL(fileURLWithPath: "/bin/sh")
        process.arguments = ["-c", "printf '%s' \"$0\" | base64 -d | shasum -a 256 | cut -d' ' -f1 | xxd -r -p | base64 | tr -d '='", blob.base64EncodedString()]
        let pipe = Pipe()
        process.standardOutput = pipe
        try? process.run()
        process.waitUntilExit()
        return String(decoding: pipe.fileHandleForReading.readDataToEndOfFile(), as: UTF8.self)
            .trimmingCharacters(in: .whitespacesAndNewlines)
    }
}

final class TmuxCommandsTests: XCTestCase {
    func testSessionsParseMostRecentFirst() {
        let output = "3 0 1700000000 main\n1 2 1700000500 work space\nbroken line\n1 0 5 \n"
        let sessions = TmuxCommands.parseSessions(output)
        XCTAssertEqual(sessions.map(\.name), ["work space", "main"])
        XCTAssertEqual(sessions.first?.windows, 1)
        XCTAssertEqual(sessions.first?.attachedClients, 2)
        XCTAssertEqual(sessions.last?.lastActivity, Date(timeIntervalSince1970: 1_700_000_000))
        XCTAssertTrue(TmuxCommands.parseSessions("").isEmpty)
    }

    func testCommandsQuoteTheName() {
        XCTAssertEqual(TmuxCommands.quote("it's"), "'it'\\''s'")
        let attach = TmuxCommands.command(for: .attach("a b", controlMode: false))
        XCTAssertTrue(attach?.hasSuffix("tmux attach-session -t '=a b'") == true, attach ?? "nil")
        let control = TmuxCommands.command(for: .attach("main", controlMode: true))
        XCTAssertTrue(control?.hasSuffix("tmux -CC attach-session -t '=main'") == true, control ?? "nil")
        let new = TmuxCommands.command(for: .new("main", controlMode: false))
        XCTAssertTrue(new?.hasSuffix("tmux new-session -A -s 'main'") == true, new ?? "nil")
        XCTAssertTrue(TmuxCommands.command(for: .new(nil, controlMode: false))?.hasSuffix("tmux new-session") == true)
        XCTAssertNil(TmuxCommands.command(for: .none))
    }

    func testASocketNameGoesToEveryCommand() {
        XCTAssertTrue(TmuxCommands.listSessions(socketName: "work").contains("tmux -L 'work' list-sessions"))
        XCTAssertTrue(TmuxCommands.listSessions().contains("tmux list-sessions"))
        let attach = TmuxCommands.command(for: .attach("main", controlMode: true), socketName: "it's")
        XCTAssertTrue(attach?.hasSuffix("tmux -L 'it'\\''s' -CC attach-session -t '=main'") == true, attach ?? "nil")
        let new = TmuxCommands.command(for: .new(nil, controlMode: false), socketName: "work")
        XCTAssertTrue(new?.hasSuffix("tmux -L 'work' new-session") == true, new ?? "nil")
        XCTAssertEqual(TmuxCommands.command(for: .new("a", controlMode: false), socketName: ""),
                       TmuxCommands.command(for: .new("a", controlMode: false)))
        XCTAssertEqual(SSHTmuxSettings(socketName: "  ").effectiveSocketName, nil)
        XCTAssertEqual(SSHTmuxSettings(socketName: " work ").effectiveSocketName, "work")
    }

    func testSessionsOnEverySocketKeepTheirSocket() {
        let output = "/tmp/tmux-501/default\t1 0 100 main\n/tmp/tmux-501/work\t2 1 200 main\n\t1 0 5 x\n"
        let sessions = TmuxCommands.parseSessions(output)
        XCTAssertEqual(sessions.map(\.socketPath), ["/tmp/tmux-501/work", "/tmp/tmux-501/default"])
        XCTAssertEqual(sessions.map(\.socketName), ["work", nil])
        XCTAssertNotEqual(sessions[0].id, sessions[1].id, "the same name on two servers")
        let attach = TmuxCommands.command(for: .attach("main", controlMode: false, socketPath: "/tmp/tmux-501/work"),
                                          socketName: "other")
        XCTAssertTrue(attach?.hasSuffix("tmux -S '/tmp/tmux-501/work' attach-session -t '=main'") == true, attach ?? "nil")
    }

    func testAProfileFromBeforeDecodes() throws {
        let old = try JSONDecoder().decode(SSHTmuxSettings.self, from: Data(#"{"attach":"ask","controlMode":true}"#.utf8))
        XCTAssertEqual(old, SSHTmuxSettings(attach: .ask, controlMode: true))
        let all = SSHTmuxSettings(attach: .ask, socketName: "w", searchesAllSockets: true)
        XCTAssertEqual(try JSONDecoder().decode(SSHTmuxSettings.self, from: JSONEncoder().encode(all)), all)
    }

    /// Against the tmux on this machine, when there is one: the listing
    /// command runs as a shell would run it.
    func testTheListingRunsInAShell() throws {
        try runListing(TmuxCommands.listSessions())
        // A server that is not there: listing does not start one.
        try runListing(TmuxCommands.listSessions(socketName: "mremote-test-\(UUID().uuidString.prefix(8))"))
        // Every socket, in a directory of its own so this machine's tmux is
        // not looked at: none there is no error.
        let dir = FileManager.default.temporaryDirectory.appendingPathComponent("mr-tmux-\(UUID().uuidString)")
        try FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: dir) }
        let output = try runListing(TmuxCommands.listSessionsOnEverySocket, tmuxDirectory: dir.path)
        XCTAssertEqual(output, "")
    }

    @discardableResult
    private func runListing(_ command: String, tmuxDirectory: String? = nil) throws -> String {
        let process = Process()
        if let tmuxDirectory {
            var environment = ProcessInfo.processInfo.environment
            environment["TMUX_TMPDIR"] = tmuxDirectory
            process.environment = environment
        }
        process.executableURL = URL(fileURLWithPath: "/bin/sh")
        process.arguments = ["-c", command]
        let stdout = Pipe()
        process.standardOutput = stdout
        process.standardError = Pipe()
        try process.run()
        let data = stdout.fileHandleForReading.readDataToEndOfFile()
        process.waitUntilExit()
        // 0 with sessions, 1 without a server, 127 without tmux: never a
        // syntax error (2).
        XCTAssertTrue([0, 1, 127].contains(process.terminationStatus), "\(process.terminationStatus)")
        return String(decoding: data, as: UTF8.self)
    }
}
