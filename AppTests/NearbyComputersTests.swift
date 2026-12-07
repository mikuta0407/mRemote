import XCTest
import SessionCore
@testable import mRemote

/// Bonjour on whatever network the Simulator is on: nothing is asserted
/// about what is found, only that browsing and resolving work when anything
/// answers (docs/screen-sharing-design.md 6).
@MainActor
final class NearbyComputersTests: XCTestCase {
    func testWhatAnswersIsListedAndResolvesToAHostName() async throws {
        let nearby = NearbyComputers()
        nearby.start()
        defer { nearby.stop() }
        let deadline = Date().addingTimeInterval(8)
        while nearby.computers.isEmpty, Date() < deadline {
            try await Task.sleep(for: .milliseconds(200))
        }
        guard let computer = nearby.computers.first, let service = computer.services.values.first else {
            throw XCTSkip("nothing on this network announces itself")
        }
        let resolved = await NearbyComputers.resolveHost(service)
        print("nearby: \(nearby.computers.map { "\($0.name) \($0.services.keys.map(\.rawValue).sorted())" }) -> \(String(describing: resolved))")
        XCTAssertNotNil(resolved)
        XCTAssertTrue(resolved?.host.hasSuffix(".local") ?? false)
    }
}
