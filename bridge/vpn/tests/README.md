# mr_vpn のテスト

## 単体（サーバー不要）

```sh
scripts/build-vpn-xcframework.sh --fetch-only     # lwIP を .build/vpn に取ってくる
cmake -S bridge/vpn -B /tmp/vpn-build -DBUILD_TESTING=ON \
  -DOPENSSL_ROOT_DIR="$(brew --prefix openssl@3)" -DMR_VPN_SANITIZER=address
cmake --build /tmp/vpn-build && ctest --test-dir /tmp/vpn-build --output-on-failure
```

ループバックのトンネル（`MR_VPN_KIND_TEST_LOOPBACK`）で、エンジン・SOCKS5・DNS・lwIP の TCP を試す。

## 実サーバー（vpntest VM）

tart の Ubuntu VM `vpntest` に、`tools/vpntest/setup-openvpn.sh`（リポジトリの外、`~/projects/mac-remote/tools`）で次を立てる。

| 名前 | 外側 | 制御チャネル | データ | 認証 | VPN 内 |
|---|---|---|---|---|---|
| A | UDP 1294 | tls-crypt | AES-256-GCM / CHACHA20-POLY1305 | 証明書 | 10.8.0.0/24 |
| B | TCP 1195 | tls-auth（SHA256） | AES-128-CBC + HMAC-SHA256、`reneg-sec 60` | ユーザー名とパスワードだけ | 10.9.0.0/24 |
| C | UDP 1196 | なし | AES-256-GCM、`compress stub-v2` | 証明書＋パスワード | 10.10.0.0/24 |

加えて SoftEther VPN Server 5.01（`tools/vpntest/setup-softether.sh`）: 仮想 HUB `VPN`、ユーザー `tester`/`vpntest1`、TCP 443 と 5555。HUB は `tap_soft`（10.11.0.1/24）にローカルブリッジし、そこで dnsmasq が DHCP（10.11.0.100–199、DNS 10.11.0.1）を配る。

どれも VPN 内の DNS（dnsmasq）が `vpntest.vpn` を答え、`:8080/8m.bin`（8 MiB）と sshd がある。

```sh
/tmp/vpn-build/vpn_live openvpn a.ovpn
/tmp/vpn-build/vpn_live openvpn b.ovpn tester vpntest1 --hold 140   # 鍵の更新を 2 回はさむ
/tmp/vpn-build/vpn_live openvpn c.ovpn tester vpntest1
/tmp/vpn-build/vpn_live softether 192.168.64.6 443 VPN tester vpntest1 --hold 90
```

2026-12-22: A・B・C とも通過（B は 140 秒で 8 MiB を 292 回、鍵の更新 2 回）。誤ったパスワードは `AUTHENTICATION`、ユーザー名の無い auth-user-pass は `CONFIGURATION` で止まる。

2026-12-22: SoftEther も通過（90 秒で 8 MiB を 1723 回、約 14 GB）。誤ったパスワードと存在しない HUB は `AUTHENTICATION`（SoftEther のエラー 9 と 8）で止まる。
