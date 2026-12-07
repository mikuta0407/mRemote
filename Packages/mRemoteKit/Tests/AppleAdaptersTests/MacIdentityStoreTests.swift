import XCTest
@testable import AppleAdapters

final class MacIdentityStoreTests: XCTestCase {
    func testAMacThatProvedItselfStaysExpectedTo() {
        let defaults = UserDefaults(suiteName: "mac-identity-\(UUID())")!
        let store = UserDefaultsMacIdentityStore(defaults: defaults)
        store.remember(MacIdentityRecord(host: "Mac.local", port: 5900, provedIdentity: true, encrypted: true))
        // A weaker login later must not lower the expectation.
        store.remember(MacIdentityRecord(host: "mac.local", port: 5900, provedIdentity: false, encrypted: false))
        let record = store.record(host: "MAC.LOCAL", port: 5900)
        XCTAssertEqual(record?.provedIdentity, true)
        XCTAssertEqual(record?.encrypted, true)
        XCTAssertNil(store.record(host: "mac.local", port: 5901))
        store.forget(host: "mac.local", port: 5900)
        XCTAssertNil(store.record(host: "mac.local", port: 5900))
    }
}
