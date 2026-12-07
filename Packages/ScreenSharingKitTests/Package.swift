// swift-tools-version: 6.2
import PackageDescription

// Marionette's tests of the code in ScreenSharingKit, unchanged, on the
// systems that code runs on (scripts/vendor-marionette.sh).
let kit: (String) -> Target.Dependency = { .product(name: $0, package: "ScreenSharingKit") }

let package = Package(
    name: "ScreenSharingKitTests",
    platforms: [.iOS(.v26), .macOS(.v26)],
    dependencies: [.package(path: "../ScreenSharingKit")],
    targets: [
        .target(name: "ARDTestSupport", path: "Tests/ARDTestSupport"),
        .testTarget(name: "ARDProtocolTests", dependencies: [kit("ARDProtocol"), "ARDTestSupport"], resources: [.copy("Fixtures")]),
        .testTarget(name: "ARDCryptoTests", dependencies: [kit("ARDCrypto"), "ARDTestSupport"]),
        .testTarget(
            name: "AppleScreenSharingTests",
            dependencies: [
                kit("AppleScreenSharing"), kit("ARDProtocol"), kit("ARDCrypto"), kit("BigInt"), kit("RemoteDesktopDecode"),
                kit("SwiftSRTP"), kit("RemoteDesktopConformance"), kit("RemoteDesktopTransport"), kit("RemoteDesktopCore"),
            ]
        ),
        .testTarget(name: "RemoteDesktopDecodeTests", dependencies: [kit("RemoteDesktopDecode")], resources: [.copy("Fixtures")]),
        .testTarget(name: "SwiftSRTPTests", dependencies: [kit("SwiftSRTP")]),
    ],
    swiftLanguageModes: [.v6]
)
