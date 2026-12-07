import XCTest

/// The list's switch between all connections and one kind.
final class ProfileKindFilterUITests: XCTestCase {
    func testOneKindShowsOnlyItsConnections() {
        let app = XCUIApplication()
        app.launchArguments += ["-mremote-ui-testing", "-mremote-ui-testing-without-animations",
                                "-mremote-ui-testing-store-screenshots"]
        app.launch()
        let filter = app.segmentedControls["profile-kind-filter"]
        XCTAssertTrue(filter.waitForExistence(timeout: 10))

        filter.buttons["SSH"].tap()
        XCTAssertTrue(app.staticTexts["開発サーバー"].waitForExistence(timeout: 5))
        XCTAssertFalse(app.staticTexts["Windows デスクトップ"].exists)

        filter.buttons["画面共有"].tap()
        XCTAssertTrue(app.staticTexts["iMac（画面共有）"].waitForExistence(timeout: 5))
        XCTAssertFalse(app.staticTexts["開発サーバー"].exists)

        filter.buttons["すべて"].tap()
        XCTAssertTrue(app.staticTexts["Windows デスクトップ"].waitForExistence(timeout: 5))
    }
}
