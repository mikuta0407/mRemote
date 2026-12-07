#!/usr/bin/env bash
# Copies the Apache-2.0 Screen Sharing stack of Marionette
# (https://github.com/TuringSoftware/Marionette) into Packages/ScreenSharingKit,
# with libsrtp (BSD-3-Clause) and BigInt (MIT) at the commits Marionette pins,
# and marks every declaration as iOS 26 so the app keeps running on iOS 17.
#
#   scripts/vendor-marionette.sh <marionette checkout> <libsrtp checkout> <BigInt checkout>
#
# Nothing GPL is copied: SwiftVNCClient and MarionetteKit's VNC parts stay out.
set -euo pipefail
M=$(cd "$1" && pwd); SRTP=$(cd "$2" && pwd); BIGINT=$(cd "$3" && pwd)
ROOT=$(cd "$(dirname "$0")/.." && pwd)
DEST="${VENDOR_DEST:-$ROOT/Packages/ScreenSharingKit}"
# Tests in a package of their own, for iOS/macOS 26: Swift Testing does not
# take suites marked @available.
TESTS="${VENDOR_TESTS:-$ROOT/Packages/ScreenSharingKitTests}"
P="$M/Packages"

rm -rf "$DEST/Sources" "$DEST/Tests" "$TESTS/Tests"
mkdir -p "$DEST/Sources" "$TESTS/Tests"

copy() { mkdir -p "$(dirname "$2")"; cp -R "$1" "$2"; }

copy "$P/RemoteDesktopCore/Sources/RemoteDesktopCore" "$DEST/Sources/RemoteDesktopCore"
copy "$P/RemoteDesktopCore/Sources/RemoteDesktopConformance" "$DEST/Sources/RemoteDesktopConformance"
for t in ARDProtocol ARDCrypto AppleScreenSharing; do
    copy "$P/AppleScreenSharing/Sources/$t" "$DEST/Sources/$t"
done
copy "$P/RemoteDesktopDecode/Sources/RemoteDesktopDecode" "$DEST/Sources/RemoteDesktopDecode"
copy "$P/SwiftSRTP/Sources/SwiftSRTP" "$DEST/Sources/SwiftSRTP"

# The transport without SSH (mRemote has its own) and without SFTP.
mkdir -p "$DEST/Sources/RemoteDesktopTransport"
for f in DirectTransportProvider Impairment Logging SOCKS5 TCPByteStream UDPDatagramChannel; do
    cp "$P/RemoteDesktopTransport/Sources/RemoteDesktopTransport/$f.swift" "$DEST/Sources/RemoteDesktopTransport/"
done
copy "$P/RemoteDesktopTransport/Sources/RemoteDesktopTransport/Resources" "$DEST/Sources/RemoteDesktopTransport/Resources"

# libsrtp: the files Marionette compiles, its headers and its licence.
C="$DEST/Sources/CLibSRTP"
copy "$P/SwiftSRTP/Sources/CLibSRTP/config" "$C/config"
copy "$P/SwiftSRTP/Sources/CLibSRTP/include" "$C/include"
mkdir -p "$C/libsrtp"
(cd "$SRTP" && tar cf - LICENSE include crypto/include srtp/srtp.c \
    crypto/cipher/cipher.c crypto/cipher/cipher_test_cases.c crypto/cipher/null_cipher.c \
    crypto/cipher/aes.c crypto/cipher/aes_icm.c crypto/hash/auth.c crypto/hash/auth_test_cases.c crypto/hash/auth_test_cases.h crypto/cipher/cipher_test_cases.h \
    crypto/hash/null_auth.c crypto/hash/hmac.c crypto/hash/sha1.c crypto/kernel/alloc.c \
    crypto/kernel/crypto_kernel.c crypto/kernel/err.c crypto/kernel/key.c crypto/math/datatypes.c \
    crypto/replay/rdb.c crypto/replay/rdbx.c) | (cd "$C/libsrtp" && tar xf -)

mkdir -p "$DEST/Sources/BigInt"
cp "$BIGINT"/Sources/*.swift "$DEST/Sources/BigInt/"
cp "$BIGINT/LICENSE.md" "$DEST/Sources/BigInt/LICENSE.md"

for t in ARDTestSupport ARDProtocolTests ARDCryptoTests AppleScreenSharingTests; do
    copy "$P/AppleScreenSharing/Tests/$t" "$TESTS/Tests/$t"
done
copy "$P/RemoteDesktopDecode/Tests/RemoteDesktopDecodeTests" "$TESTS/Tests/RemoteDesktopDecodeTests"
copy "$P/SwiftSRTP/Tests/SwiftSRTPTests" "$TESTS/Tests/SwiftSRTPTests"
# Needs a real Mac and Marionette's test settings.
rm -f "$TESTS/Tests/AppleScreenSharingTests/LiveTests.swift"

cp "$M/LICENSE-APACHE" "$DEST/LICENSE-APACHE"
cp "$M/NOTICE" "$DEST/NOTICE-Marionette"
cp "$M/Docs/protocol/apple-screen-sharing.md" "$DEST/apple-screen-sharing.md"

find "$DEST/Sources" -name '*.swift' ! -path '*/BigInt/*' -print0 |
    xargs -0 python3 "$ROOT/scripts/mark-availability.py"

# mRemote's own changes, against the marked sources, in order.
for patch in "$ROOT"/scripts/marionette-patches/*.patch; do
    [ -e "$patch" ] || continue
    patch -s -p1 -d "$DEST" < "$patch"
done

{
    echo "Marionette $(git -C "$M" rev-parse HEAD)"
    echo "libsrtp $(git -C "$SRTP" rev-parse HEAD)"
    echo "BigInt $(git -C "$BIGINT" rev-parse HEAD)"
} > "$DEST/VENDORED"
echo "vendored into $DEST"
