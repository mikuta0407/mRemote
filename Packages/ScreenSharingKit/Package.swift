// swift-tools-version: 6.2
import PackageDescription

// Apple's Screen Sharing protocol (Standard and High Performance), taken from
// Marionette (https://github.com/TuringSoftware/Marionette, Apache-2.0) by
// scripts/vendor-marionette.sh; see VENDORED for the commits and
// NOTICE-Marionette for its third-party work. The sources are Marionette's
// own except that every declaration is marked iOS 26: the app runs on iOS 17
// and offers Screen Sharing where this code can run. Change them by changing
// the script, not by hand, so a newer Marionette can be taken the same way.
let marionetteOptimised: [SwiftSetting] = [.unsafeFlags(["-O"])]

let package = Package(
    name: "ScreenSharingKit",
    defaultLocalization: "en",
    platforms: [.iOS(.v17), .macOS(.v14), .macCatalyst(.v17)],
    products: [
        .library(name: "AppleScreenSharing", targets: ["AppleScreenSharing"]),
        .library(name: "RemoteDesktopCore", targets: ["RemoteDesktopCore"]),
        .library(name: "RemoteDesktopTransport", targets: ["RemoteDesktopTransport"]),
        // For ScreenSharingKitTests.
        .library(name: "ARDProtocol", targets: ["ARDProtocol"]),
        .library(name: "ARDCrypto", targets: ["ARDCrypto"]),
        .library(name: "RemoteDesktopDecode", targets: ["RemoteDesktopDecode"]),
        .library(name: "SwiftSRTP", targets: ["SwiftSRTP"]),
        .library(name: "BigInt", targets: ["BigInt"]),
        .library(name: "RemoteDesktopConformance", targets: ["RemoteDesktopConformance"]),
    ],
    targets: [
        .target(name: "BigInt", exclude: ["LICENSE.md"]),
        .target(
            name: "CLibSRTP",
            exclude: ["libsrtp/LICENSE"],
            sources: [
                "libsrtp/srtp/srtp.c",
                "libsrtp/crypto/cipher/cipher.c",
                "libsrtp/crypto/cipher/cipher_test_cases.c",
                "libsrtp/crypto/cipher/null_cipher.c",
                "libsrtp/crypto/cipher/aes.c",
                "libsrtp/crypto/cipher/aes_icm.c",
                "libsrtp/crypto/hash/auth.c",
                "libsrtp/crypto/hash/auth_test_cases.c",
                "libsrtp/crypto/hash/null_auth.c",
                "libsrtp/crypto/hash/hmac.c",
                "libsrtp/crypto/hash/sha1.c",
                "libsrtp/crypto/kernel/alloc.c",
                "libsrtp/crypto/kernel/crypto_kernel.c",
                "libsrtp/crypto/kernel/err.c",
                "libsrtp/crypto/kernel/key.c",
                "libsrtp/crypto/math/datatypes.c",
                "libsrtp/crypto/replay/rdb.c",
                "libsrtp/crypto/replay/rdbx.c",
            ],
            publicHeadersPath: "include",
            cSettings: [
                .define("HAVE_CONFIG_H"),
                .headerSearchPath("config"),
                .headerSearchPath("libsrtp/include"),
                .headerSearchPath("libsrtp/crypto/include"),
            ]
        ),
        .target(name: "SwiftSRTP", dependencies: ["CLibSRTP"]),
        .target(name: "RemoteDesktopCore", resources: [.process("Resources")]),
        .target(name: "RemoteDesktopConformance", dependencies: ["RemoteDesktopCore"]),
        .target(name: "RemoteDesktopTransport", dependencies: ["RemoteDesktopCore"], resources: [.process("Resources")]),
        .target(name: "RemoteDesktopDecode"),
        .target(
            name: "ARDProtocol",
            dependencies: ["RemoteDesktopCore"],
            resources: [.process("Resources")],
            swiftSettings: marionetteOptimised,
            linkerSettings: [.linkedLibrary("z")]
        ),
        .target(name: "ARDCrypto", dependencies: ["ARDProtocol", "BigInt"], swiftSettings: marionetteOptimised),
        .target(
            name: "AppleScreenSharing",
            dependencies: ["ARDProtocol", "ARDCrypto", "RemoteDesktopCore", "SwiftSRTP", "RemoteDesktopDecode"],
            resources: [.process("Resources")]
        ),
    ],
    swiftLanguageModes: [.v6]
)
