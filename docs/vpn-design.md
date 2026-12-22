# アプリ内 VPN 設計（OpenVPN / SoftEther）

iOS 全体の VPN（Network Extension）を使わずに、mRemote の中だけで VPN につなぐ。VPN の先にある Windows・Mac・SSH サーバーへの接続にだけ使い、端末のほかの通信は変えない。

本文書の状態: **設計（2026-12-22）**。

## 1. スコープ

### 1.1 対象

- **OpenVPN プロトコル**（クライアント）。OpenVPN 2.4 以降のサーバーと、SoftEther VPN Server の「OpenVPN 互換機能」（初期設定で有効）につなぐ。
  - UDP と TCP。
  - `dev tun`（L3）。`dev tap`（L2）は SoftEther の互換機能用に後で足す（§4.6）。
  - 認証: クライアント証明書、ユーザー名とパスワード（`auth-user-pass`）、その両方。
  - `tls-auth` / `tls-crypt`。`tls-crypt-v2` は後続。
  - データチャネル: AES-128/256-GCM、CHACHA20-POLY1305（NCP で交渉）。SoftEther や古いサーバーのための AES-CBC + HMAC-SHA1/256。
  - `.ovpn` ファイルの取り込み（インライン `<ca>` `<cert>` `<key>` `<tls-auth>` `<tls-crypt>` を含む）。
- **SoftEther VPN プロトコル**（クライアント）。SoftEther VPN Server の仮想 HUB に、HTTPS（TCP 443 など）でつなぐ。
  - パスワード認証（標準パスワード）。証明書認証と RADIUS は後続。
  - L2（Ethernet フレーム）。アドレスは仮想 HUB の DHCP（SecureNAT など）でもらう。
- 接続先（RDP・SSH）から、既存のプロキシと同じように「VPN」を選べる。

### 1.2 対象外

- iOS 全体の VPN、Network Extension、オンデマンド接続。
- サーバー機能、VPN 経由のインターネット通信、端末のほかのアプリからの利用。
- L2TP/IPsec、SSTP、WireGuard（要望があれば同じ土台に足せる）。

## 2. 全体の形

```
RDP bridge (FreeRDP) ─┐
SSH bridge (libssh2) ─┼─ SOCKS5 (127.0.0.1:ランダム、RFC 1929 のランダムな認証) ─┐
                      ┘                                                            │
                                    mr_vpn (C)                                     │
   ┌───────────────────────────────────────────────────────────────────────────────┘
   │ SOCKS5 サーバー → lwIP の TCP/UDP → 仮想インターフェース（L3: IP パケット / L2: Ethernet フレーム）
   │                                            │
   │                       OpenVPN クライアント │ SoftEther クライアント
   │                                            │
   └──────────────── 端末の普通のソケット（UDP/TCP、TLS は OpenSSL）──→ VPN サーバー
```

- VPN の中の TCP/IP は、アプリの中で動かす **lwIP**（BSD-3-Clause）が受け持つ。カーネルのネットワークは VPN サーバーへの外側の通信にしか使わない。
- RDP と SSH の bridge は、すでに SOCKS5 プロキシに対応している。VPN は「ループバックの SOCKS5 プロキシ」として見せるので、bridge 側の変更は SOCKS5 のユーザー名・パスワード認証（RFC 1929）だけで済む。
  - iOS のループバックはほかのアプリからも届く。そのため、トンネルごとに作るランダムなユーザー名とパスワードを知らない接続は断る。
- 画面共有（Marionette）はプロキシに対応していない。標準モード（TCP）は後で `RemoteDesktopTransport` の TransportProvider として lwIP につなぐ（§7）。

## 3. 採用ライブラリと自作の範囲

| 部分 | 採用 | 理由 |
|---|---|---|
| TCP/IP | lwIP 2.2.x（BSD-3-Clause）をピン留めしてソースから組み込む | 小さい C 実装で、TCP・UDP・DNS・DHCP・ARP がそろう。NO_SYS モードで自前のスレッドから回せる |
| TLS・暗号 | FreeRDP.xcframework の OpenSSL（SSH bridge と同じく二重にリンクしない） | 制御チャネルの TLS をメモリ BIO で回せる。AES-GCM・ChaCha20-Poly1305・HMAC がそろう |
| OpenVPN | **自作** | 公式の OpenVPN 2.x は GPL-2.0、OpenVPN 3 Core は AGPL-3.0、Passepartout は GPL-3.0 で、MIT のアプリに静的リンクできない。まとまった仕様書は無いので、OpenVPN 2.6 のプロトコル文書（`doc/doxygen/doc_protocol_overview.h` など）と Wireshark の dissector を手がかりに、コードは写さずに書く |
| SoftEther | **自作**。SoftEther VPN（Apache-2.0）のソースを読んで書く | 公式クライアントは仮想 NIC 前提で、ライブラリとして取り出せない |
| SHA-0 | 自作（SoftEther のパスワードハッシュ用） | OpenSSL 3 で廃止済み |

## 4. OpenVPN クライアント

### 4.1 外側のトランスポート

- UDP: 1 パケット = 1 OpenVPN パケット。
- TCP: 各パケットの前に 2 バイトの長さ。
- `remote` が複数あれば順に試す（`remote-random` は対応しない）。`proto udp`/`tcp-client`、`port`、`connect-retry` を読む。

### 4.2 制御チャネル

- opcode: `P_CONTROL_HARD_RESET_CLIENT_V2`（`tls-crypt-v2` 用の V3 は後続）、`P_CONTROL_HARD_RESET_SERVER_V2`、`P_CONTROL_V1`、`P_ACK_V1`、`P_CONTROL_SOFT_RESET_V1`、`P_DATA_V2`（peer-id 付き）、`P_DATA_V1`。
- 信頼性層: パケット ID、ACK の配列、再送（初回 1 秒から倍々、上限 `hand-window` 60 秒）、受信順の並べ替え。
- `tls-auth`: HMAC（`auth` の digest、既定 SHA1）＋リプレイ防止のパケット ID と時刻。`key-direction` を読む。
- `tls-crypt`: AES-256-CTR ＋ HMAC-SHA256（鍵は 2048 bit の静的鍵から方向ごとに取る）。
- TLS は OpenSSL の `SSL` をメモリ BIO 2 本で回し、平文側に key method 2 のメッセージを流す。
  - サーバー証明書は `<ca>` で検証する。`verify-x509-name` と `remote-cert-tls server` を見る。`<ca>` が無い設定は取り込みで断る。
- key method 2: クライアントの乱数（pre-master 48 バイト＋random1/random2 各 32 バイト）、options 文字列、`auth-user-pass` のユーザー名とパスワード、peer info（`IV_VER`、`IV_PLAT=ios`、`IV_PROTO`、`IV_CIPHERS`、`IV_NCP=2`）。
- 鍵の導出: `tls-ekm`（`IV_PROTO` の bit 3 で交渉、TLS の exporter "EXPORTER-OpenVPN-datakeys"）を優先し、できないサーバーには OpenVPN の PRF（TLS 1.0 PRF、MD5/SHA1）で導出する。
- `PUSH_REQUEST` を送り、`PUSH_REPLY` から `ifconfig`、`ifconfig-ipv6`、`route`、`dhcp-option DNS`、`peer-id`、`cipher`、`topology`、`ping`/`ping-restart`、`auth-token` を読む。`AUTH_FAILED` と `RESTART` を扱う。
- 再ネゴシエーション: サーバーからの `P_CONTROL_SOFT_RESET_V1` と、`reneg-sec`（既定 3600 秒）でのクライアントからの開始。新旧の鍵を `key-id` で区別し、切り替えの間は両方で受ける。

### 4.3 データチャネル

- AEAD（GCM / ChaCha20-Poly1305）: パケット ID（32 bit）を nonce の頭に、残りは鍵ごとの implicit IV。`P_DATA_V2` のヘッダーを AD に入れる。
- CBC + HMAC: HMAC（encrypt-then-MAC）、ランダム IV、パケット ID と時刻（`no-replay` でなければ）。
- 圧縮: 圧縮はしない。サーバーが `comp-lzo` / `compress` を push してきたら、1 バイトの「圧縮なし」印を付け外しする（`compress stub-v2` 相当）。LZO・LZ4 で圧縮されたパケットが来たら捨ててログに残す。
- keepalive: `ping` 間隔で固定の 16 バイトのピングを送る。`ping-restart` 秒何も来なければ切れたとみなす。
- リプレイ防止: 64 個のウィンドウ。

### 4.4 仮想インターフェース（L3）

- lwIP の netif を 1 つ作り、`output` で IP パケットをデータチャネルに入れる。受けた IP パケットは `netif->input` に渡す。
- アドレスとネットマスクは `ifconfig`（`topology subnet` / `net30` を区別）。経路はすべてこの netif に向ける（VPN の外にはどのみち出られない）。
- DNS は `dhcp-option DNS` のサーバーに lwIP の DNS クライアントで問い合わせる。名前は SOCKS5 の domain 形式で bridge から届くので、VPN の中の名前で引ける。
- MTU は `tun-mtu`（既定 1500）から、`mssfix`（既定 1492 相当）を TCP の MSS に反映する。

### 4.5 対応する `.ovpn` の指示子

`client`、`dev tun`、`proto`、`remote`、`port`、`resolv-retry`、`nobind`、`persist-*`（無視）、`ca`、`cert`、`key`、`pkcs12`（後続）、`tls-auth`、`tls-crypt`、`key-direction`、`cipher`、`data-ciphers`、`data-ciphers-fallback`、`auth`、`auth-user-pass`、`remote-cert-tls`、`verify-x509-name`、`tls-version-min`、`reneg-sec`、`comp-lzo`、`compress`、`tun-mtu`、`mssfix`、`verb`（無視）、`mute`（無視）、`redirect-gateway`（無視：VPN の外へは出ない）。

知らない指示子は一覧にして編集画面に出す（SSH の設定取り込みと同じ）。接続を断るのは、意味が変わるもの（`dev tap` を除く L2 前提の設定、`http-proxy`、`socks-proxy`、外部プログラムを呼ぶもの）だけにする。

### 4.6 SoftEther の互換機能と `dev tap`

SoftEther が出力する設定例は「リモートアクセス（`dev tun`）」と「サイト間ブリッジ（`dev tap`）」の 2 種類ある。前者で足りるので `dev tun` を先にする。`dev tap` は §5 の L2 netif（ARP と DHCP）を共有して後から足す。

## 5. SoftEther クライアント

SoftEther VPN 4.x（`Cedar/Protocol.c`、`Cedar/Connection.c`、`Cedar/Session.c`、`Mayaqua/Pack.c`）の動きに合わせる。

1. TCP でつなぎ TLS（OpenSSL）。サーバー証明書は、利用者が保存した証明書か、初回確認（SSH のホスト鍵と同じ TOFU。SHA-256 の指紋を表示）で信頼する。
2. HTTP `POST /vpnsvc/connect.cgi`、`Content-Type: image/jpeg` で「watermark」（SoftEther の固定バイナリ）と乱数を送る。
3. サーバーの Hello（PACK 形式: `hello`、`version`、`build`、`random` 20 バイト）を受ける。
4. 認証の PACK を送る: `method=login`、`hubname`、`username`、`authtype=1`（パスワード）、`secure_password = SHA0(SHA0(password + UPPER(username)) + random)`、`protocol=0`（TCP）、`max_connection=1`、`use_encrypt=1`、`use_compress=0`、`half_connection=0`、クライアント情報（`client_str`、`client_ver`、`client_build`）、`unique_id`（端末ごとの乱数、保存する）。
5. 応答の `error` を見て、成功ならセッションの PACK（`session_name`、`connection_name`、`policy:*`）を受ける。
6. 以降、同じ TLS の上で「ブロック数（u32）＋（長さ u32＋Ethernet フレーム）×n」を送受信する。ブロック数 `0xffffffff` は keepalive（乱数長の詰め物）。
7. L2 netif: lwIP の `etharp` と `dhcp` を有効にし、ランダムなローカル MAC（`5E:` で始まる SoftEther 流の範囲）で DHCP を取る。DNS は DHCP の option 6。

複数 TCP（`max_connection` > 1）、UDP アクセラレーション、R-UDP、VPN Azure、NAT-T は後続。

## 6. C ABI（`mr_vpn`）

SSH bridge と同じ型にする。

- `mr_vpn_tunnel_create(config, callbacks)` → opaque handle。config は種類（OpenVPN/SoftEther）、`.ovpn` の文字列または SoftEther のホスト・ポート・HUB、ユーザー名・パスワード（create 中にコピーし、すべての後始末で消去する）、信頼済みのサーバー証明書の指紋。
- `mr_vpn_tunnel_run(handle)` は専用スレッドで回る。中で外側のソケット、OpenVPN/SoftEther の状態機械、lwIP のタイマー、SOCKS5 の待ち受けを `poll` で 1 本のスレッドに載せる（lwIP は NO_SYS=1 でスレッド安全ではないため）。
- callback: 状態（接続中・接続済み・再接続中・失敗）、SOCKS5 のポートと認証情報（接続済みのとき 1 回）、確認が要るサーバー証明書（SoftEther の初回、OpenVPN で `<ca>` に合わない）、統計（送受信バイト、往復時間）。
- `mr_vpn_tunnel_respond(handle, challenge_id, accept)`、`mr_vpn_tunnel_request_stop`、`mr_vpn_tunnel_destroy`。
- `mRemoteVPN.xcframework`（lwIP ＋ `mr_vpn`）。OpenSSL は FreeRDP.xcframework のヘッダーに対してコンパイルし、同梱しない（`scripts/build-vpn-xcframework.sh` が `EVP_*` の定義が無いことを検査する）。

## 7. アプリ側

### 7.1 保存

- `ProxyKind` に `openVPN` と `softEther` を足す。`ProxyServer` に `vpn: VPNConfiguration?` を持たせる。
  - OpenVPN: `.ovpn` の本文（鍵を除く）、取り込んだ名前。
  - SoftEther: ホスト、ポート（既定 443）、仮想 HUB 名、ユーザー名。
- 秘密（`.ovpn` の `<key>`、`<tls-auth>`/`<tls-crypt>` の鍵、パスワード）はキーチェーン（既存の `CredentialRepository` と同じ扱い。iCloud キーチェーンで同期するかは選べる）。
- 保存形式は schema v7。VPN のプロキシを読めるのは v7 以降だけなので、iCloud 同期では VPN のプロキシだけ v7 で書く（画面共有のときと同じ）。

### 7.2 トンネルの管理

- `VPNTunnelManager`（actor）が VPN ごとに 1 本のトンネルを持ち、使う接続の数で参照を数える。最初の接続で張り、最後の接続が終わって 30 秒たったら閉じる。
- RDP・SSH のセッションは、接続の前にトンネルの SOCKS5 の宛先を受け取り、普通の SOCKS5 プロキシとして bridge に渡す。トンネルが切れたら、そのトンネルを使うセッションは「VPN が切れました」で失敗にし、既存の自動再接続の規則に乗せる（再接続はトンネルの張り直しから）。
- バックグラウンド: 既存の `BackgroundGrace` の間だけ生きる。戻ってきたらトンネルから張り直す。
- 画面共有の標準モードは、Marionette の TransportProvider を `mr_vpn` の TCP に直接つなぐ形で後続（`mr_vpn_tcp_connect` を足す）。高パフォーマンスは UDP を同じように通せば動くはずだが、確かめてから対応とする。

### 7.3 UI

- 設定 › プロキシ（「プロキシと VPN」に改名）に「VPN を追加」→「OpenVPN（.ovpn を読み込む）」「SoftEther」。
- 編集画面: 名前、（OpenVPN）読み込んだ設定の要約と知らなかった指示子、ユーザー名・パスワード、（SoftEther）ホスト・ポート・HUB・ユーザー名・パスワード、接続テスト（トンネルを張り、割り当てられたアドレスと DNS を表示して閉じる）。
- 接続先の編集画面のプロキシの選択肢に VPN が並ぶ。セッションのメニューの通信状況に、VPN 名と VPN 内のアドレスを出す。
- 本人確認（Face ID / Touch ID）の設定は、VPN のパスワードと鍵にも適用する。

## 8. テスト

- `bridge/vpn/tests`（host の CMake/ctest）:
  - 単体: PACK の読み書き、SHA-0、OpenVPN のパケットの組み立てと分解、リプレイウィンドウ、`.ovpn` の解析、tls-crypt の既知の値。
  - 結合: Linux の tart VM（`vpntest`）に OpenVPN 2.6 と SoftEther VPN Server を立て、host の試験プログラムからトンネルを張り、VPN の中の sshd と HTTP に SOCKS5 経由でつなぐ。UDP/TCP、GCM/ChaCha/CBC、tls-auth/tls-crypt、証明書/パスワード、再ネゴシエーション（`reneg-sec 30`）を組み合わせる。
- アプリ: `ProxyServer` の保存と移行、`.ovpn` 取り込み（SessionCore の `swift test`）。実機で VPN 越しの RDP と SSH。

## 9. 実装の順番

1. lwIP の取り込みと SOCKS5 サーバー（相手はループバックの netif で試す）。
2. OpenVPN（UDP、GCM、証明書）→ TCP、tls-auth/tls-crypt、パスワード、CBC、再ネゴシエーション。
3. bridge の RFC 1929、`mRemoteVPN.xcframework`、アプリ側の保存・管理・UI。
4. SoftEther（パスワード、DHCP）。
5. 画面共有の標準モード、`dev tap`。
