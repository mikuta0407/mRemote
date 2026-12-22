# Third-party notices

The Phase 0 native binary contains code from the following projects:

- FreeRDP and WinPR, Copyright their respective contributors, licensed under Apache-2.0.
- OpenSSL, Copyright OpenSSL contributors, licensed under Apache-2.0.
- TPCircularBuffer, Copyright (C) 2012-2013 A Tasty Pixel, licensed under the Zlib license.
- The WinPR internal MD4/MD5 implementations by Alexander Peslyak (Solar Designer), dedicated to
  the public domain with permissive fallback terms if that dedication is ineffective.
- WinPR's HashTable implementation, based on a public-domain implementation by Keith Pomakis;
  WinPR's changes remain Apache-2.0.
- macrdpx (Mac RDP eXtensions, `external/macrdpx`), Copyright (c) 2026 mikuta0407, licensed under
  the MIT license. Compiled into the bridge.
- libssh2, Copyright the libssh2 project and its contributors, licensed under the BSD-3-Clause
  license. Built from the commit in `config/dependencies/libssh2.lock` into `mRemoteSSH.xcframework`.
- lwIP, Copyright (c) 2001, 2002 Swedish Institute of Computer Science and the lwIP contributors,
  licensed under the BSD-3-Clause license. Built from the commit in `config/dependencies/lwip.lock`
  into `mRemoteVPN.xcframework` (the in-app VPN's TCP/IP stack).
- SoftEther VPN, Copyright (c) SoftEther VPN Project, licensed under Apache-2.0: the native
  protocol's signature bytes (`bridge/vpn/src/softether_watermark.c`, from `Cedar/WaterMark.c`)
  are copied into `mRemoteVPN.xcframework`; the rest of the SoftEther client is written for mRemote
  from SoftEther's published sources. No OpenVPN code is used: the OpenVPN client is written from the
  protocol.
- SwiftTerm, Copyright (c) Miguel de Icaza and contributors, licensed under the MIT license. Linked
  as a Swift package, version 1.20.0.
- Marionette (Apple Screen Sharing protocol: `Packages/ScreenSharingKit`), Copyright (c) 2026
  Turing Software, LLC, licensed under Apache-2.0. Only its Apache-2.0 packages are used (none of
  its GPL code); every declaration is marked for iOS 26 by `scripts/vendor-marionette.sh`. Its own
  notice, which credits remotex and rootshell-vnc (MIT), is in `licenses/Marionette-NOTICE.txt`.
- libsrtp, Copyright (c) 2001-2017 Cisco Systems, Inc., licensed under the BSD-3-Clause license.
  Compiled from source in `Packages/ScreenSharingKit`.
- BigInt, Copyright (c) 2016-2017 Károly Lőrentey, licensed under the MIT license. Compiled from
  source in `Packages/ScreenSharingKit`.
- Unicode CLDR `windowsZones.xml` data represented by WinPR's generated `WindowsZones.c`,
  Copyright Unicode, Inc., licensed under Unicode-DFS-2016.

The distributed license/notice texts are:

- [`licenses/Apache-2.0.txt`](licenses/Apache-2.0.txt)
- [`licenses/TPCircularBuffer-Zlib.txt`](licenses/TPCircularBuffer-Zlib.txt)
- [`licenses/Solar-Designer-MD4-MD5.txt`](licenses/Solar-Designer-MD4-MD5.txt)
- [`licenses/Keith-Pomakis-HashTable-public-domain.txt`](licenses/Keith-Pomakis-HashTable-public-domain.txt)
- [`licenses/Unicode-DFS-2016.txt`](licenses/Unicode-DFS-2016.txt)
- [`licenses/macrdpx-MIT.txt`](licenses/macrdpx-MIT.txt)
- [`licenses/libssh2-BSD-3-Clause.txt`](licenses/libssh2-BSD-3-Clause.txt)
- [`licenses/lwIP-BSD-3-Clause.txt`](licenses/lwIP-BSD-3-Clause.txt)
- [`licenses/SwiftTerm-MIT.txt`](licenses/SwiftTerm-MIT.txt)
- [`licenses/Marionette-NOTICE.txt`](licenses/Marionette-NOTICE.txt)
- [`licenses/libsrtp-BSD-3-Clause.txt`](licenses/libsrtp-BSD-3-Clause.txt)
- [`licenses/BigInt-MIT.txt`](licenses/BigInt-MIT.txt)

Exact upstream project licenses and the separately licensed bundled source files are verified by
the SHA-256 values in `config/dependencies/freerdp.lock` before a binary is built.

No project-level upstream `NOTICE` file is present at the locked FreeRDP commit or in the locked
OpenSSL release archive. The file-level notices enumerated above are nevertheless part of this
distribution. OpenSSL's `ACKNOWLEDGEMENTS.md` is informational rather than a redistribution notice;
it should be reviewed again when OpenSSL is updated.
