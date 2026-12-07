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

## 4. 未対応・今後

- プロキシと SSH トンネルを経由する接続（高パフォーマンスは UDP の直結が必須。標準モードは経由できるが未実装）。
- 英数／かなキー（keysym では送れない。Apple の 0x10 入力でキーコードを送る方式が要る）。
- ファイル転送、ファイルのドラッグ、画像のクリップボード、カーテンの切り替え、HDR（10 ビット）、複数の仮想ディスプレイ、統計表示。
- GPU のゼロコピー描画。現在は RDP と同じく CPU でコピーしてテクスチャに転送している。
- Mac で SRP 認証に成功した記録を残し、次回以降はより弱いログイン方式を拒否する機能（Marionette の `requiresServerAuthentication`）。
