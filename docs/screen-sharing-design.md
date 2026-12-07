# 画面共有（Apple Screen Sharing）設計

Mac 標準の「画面共有」（Apple Remote Desktop のプロトコル、TCP 5900）への接続。標準モードと高パフォーマンスモード（HEVC 4:4:4、音声つき）の両方に対応する。

## 1. プロトコル実装の出どころ

プロトコル本体は [Marionette](https://github.com/TuringSoftware/Marionette)（UTM の開発元 Turing Software 製）のものを使う。

- 使うのは Apache-2.0 のパッケージだけ：RemoteDesktopCore、AppleScreenSharing（ARDProtocol・ARDCrypto）、RemoteDesktopDecode、SwiftSRTP、RemoteDesktopTransport の TCP/UDP 部分。
- これらとあわせて libsrtp（BSD-3-Clause）と BigInt（MIT）をソースから組み込む。
- Marionette 全体を GPL にしている LibVNCClient（SwiftVNCClient）は使わない。
- 取り込みは `scripts/vendor-marionette.sh`、取り込んだ commit は `Packages/ScreenSharingKit/VENDORED` に記録する。
- 取り込んだソースは手で直さない。直すときはスクリプトを変えて、もう一度取り込む。
- Marionette 側のテスト（約 480 件）は `Packages/ScreenSharingKitTests` で `swift test` を実行して確認する。

## 2. iOS 17 との両立

Marionette は iOS 26 以降を前提にしている（Mutex、InlineArray、CVReadOnlyPixelBuffer を使う）。mRemote は iOS 17 以降に対応したまま、画面共有だけを iOS 26 以降で使えるようにする。

- `scripts/mark-availability.py` が、取り込んだソースのトップレベル宣言すべてに `@available(iOS 26, …)` を付ける。パッケージ自体の対象 OS は iOS 17 にする。
- アプリ側で取り込んだコードを使う箇所（`App/ScreenSharing/`）も `@available(iOS 26, …)` にする。セッションのファクトリは `#available` の中でだけ登録する。
- iOS 18 で入った `libswiftSynchronization` は weak link になる。ほかに新しい OS 専用のフレームワークはリンクしない。
- iOS 25 以前では、画面共有の接続先を保存はできるが、接続はできない。編集画面でその旨を表示する。
- Swift Testing のスイートには `@available` を付けられない。そのためテストは iOS 26 用の別パッケージに置く。

## 3. mRemote との対応

| Marionette | mRemote |
|---|---|
| `AppleScreenSharingBackend.connect` | `ScreenSharingRemoteSession`（接続のたびに新しい Marionette のセッションを作る） |
| `PromptHandler`（資格情報、ログイン中ユーザーの選択） | `SessionChallenge.credential` / `.macSession` |
| ディスプレイごとの `FrameMailbox` | `ScreenSharingCompositor` が 1 枚の BGRA デスクトップに合成し、damage だけをコピーして `LatestDesktopFrameStore` に渡す |
| `InputSink`（HID キー、絶対座標、精密スクロール、ジェスチャ） | `ScreenSharingInputSink`（`MacInputSink`）。座標は `ScreenSharingGeometry` でディスプレイとその中の座標に戻す |
| `AudioOutput`（Float32） | Int16 に変換して `PCMAudioStream` に渡す |
| `ClipboardSync` | テキストのクリップボード（`ClipboardCapableSession`） |
| `DisplayConfiguration`（仮想ディスプレイ） | `requestDesktopSize`。高パフォーマンスで「この端末に合わせる」を選んだときだけ使う。Retina として、ピクセル数の半分をポイント数にする |

キーの扱い：

- Apple のプロトコルはキーを位置ではなく文字（X11 keysym）として送る。
- そのため、接続先のキーボード設定（US でなければ JIS）から、そのキーが打つ文字を決めてから渡す。
- ⌘ や Ctrl と組み合わせたショートカットは、修飾キーを外したときの文字で送る。

モードの選び方：

- 「自動」は、まず高パフォーマンスで接続する。モードが使えない（`modeUnavailable`）、相手が使用中（`busy`）、または非対応（`unsupportedServer`）のときだけ、標準モードに切り替える。
- 認証の失敗や、相手が本人だと確認できない場合（`serverNotAuthenticated` など）は切り替えずにそこで止める。Marionette の ConnectionLadder と同じ規則で、偽物のサーバーにパスワードを渡さないためである。

保存の互換性：

- 接続先の保存形式は schema v6 になる。画面共有の接続先を読めるのは v6 以降だけである。
- iCloud 同期では、画面共有の接続先だけを v6 として書き、ほかの接続先は v5 のまま書く。これにより、0.6.0 の端末とも画面共有以外の接続先は同期が続く。

## 4. 描画

- 表示するディスプレイが 1 枚のとき（高パフォーマンスで端末に合わせた仮想ディスプレイ、標準でディスプレイ 1 枚の Mac）、デコーダーが出した IOSurface の `CVPixelBuffer` を `DesktopFrame.surface` としてそのまま渡す。`RemoteDesktopView` は `CVMetalTextureCache` で包み、damage の矩形だけをデスクトップのテクスチャへ GPU でコピー（blit）する。CPU のコピーはしない。
- 2 枚以上のディスプレイは、従来どおり CPU で 1 枚に合成する。1 枚から複数枚に変わるときは、最後に渡した絵を合成バッファへ書いてから合成に戻す。
- RDP は H.264（AVC420/444）を bridge が VideoToolbox でデコードしているが、FreeRDP の GDI サーフェス（他のコーデックと混ざる）へ CPU でコピーしているため、同じ方法はそのままでは使えない。

## 5. 本人確認とダウングレード防止

- SRP でログインできた（Mac がパスワードを知っていると証明した）ことと、セッションが暗号化されていたことを、ホストとポートごとに記録する（`MacIdentityStore`、UserDefaults）。一度記録した強さは下げない。
- 次からの接続では Marionette の `requiresServerAuthentication` / `requiresEncryption` を立てる。証明できないログインしか出さない相手には何も送らない。
- `identityUnverifiable`（記録のある Mac が SRP を出さない、Mac でない）のときは `SessionChallenge.unverifiedMac` で利用者に聞く。「今回だけ」か「受け入れる」（記録を消す）を選べる。`serverNotAuthenticated`（SRP の証明が合わない＝なりすまし）と `notEncrypted` は聞かずに止める。

## 6. 英数／かな

- keysym では Mac に届かないため、暗号化入力（`0x10`）のキーブロックに Mac の仮想キーコード（`kVK_JIS_Eisu` 0x66、`kVK_JIS_Kana` 0x68）とキーボード種別を入れ、フラグのビット 1（キーコードを使う）を立てて送る。Marionette への変更で、`scripts/marionette-patches/` にパッチとして置き、取り込みスクリプトが当てる。

## 7. 近くのコンピューター（Bonjour）

- 一覧の「近くのコンピューター」を開いている間だけ `_rfb._tcp`（画面共有）・`_ssh._tcp`（リモートログイン）・`_rdp._tcp` を探す。名前ごとにまとめ、選んだ方式で新しい接続先の編集画面を開く。ホスト名は `NetService` の解決で `.local` 名にする（DHCP で変わる IP にしない）。

## 8. 未対応・今後

- プロキシと SSH トンネルを経由する接続（高パフォーマンスは UDP の直結が必須。標準モードは経由できるが未実装）。
- ファイル転送、ファイルのドラッグ、カーテンの切り替え（接続中）、HDR（10 ビット）、複数の仮想ディスプレイ。
- Mac が「観察のみ」しか許していないとき（システム設定で画面の操作を許可していない）の表示。入力は Mac 側で捨てられる。
