# OBS WHIP 入力: sardry の作業計画

関連ドキュメント: `libwebrtc_patch_plan.md` (パッチで運用する libwebrtc), `flutter_webrtc_fork_plan.md` (flutter_webrtc フォーク)

## 1. 目的とスコープ

- 画面共有のソースとして「OBS (WHIP)」を選べるようにします。
- OBS はストリームを、アプリが localhost で立てる WHIP のエンドポイントに送ります。アプリは受け取った H.264 をデコードも再エンコードもせず、flutter_webrtc フォークの `EncodedRelay` を使って画面共有として LiveKit に配信します。
- PoC のスコープ: Linux x64、映像のみ、開発者向けの設定の裏に隠します。
- libwebrtc の運用がフォークから「上流 + パッチ」に変わっても、アプリ側は変わりません。

## 2. 背景

| 選択肢 | 結果 |
|---|---|
| OBS のプロジェクターをウィンドウキャプチャする | 今のままで動くが、ウィンドウを開いておく必要があり、再エンコードも入る |
| OBS の仮想カメラ | コストは低いが、音声がなく、Linux では v4l2loopback が要る |
| アプリで WHIP を受けてパススルーする | 採用。再エンコードなし、E2EE が効く、音声はあとから足せる |
| WHIP で LiveKit Ingress に送る | 不採用。メディアの E2EE がかからず、MatrixRTC の参加者にならず、クライアントからは Ingress を作れない |
| RTMP / SRT / NDI | 不採用。遅延が大きいか、コストが高い (フレームの注入とライセンス) |

## 3. 現状

- 画面共有の制御: `lib/features/voice/controller/voice_screen_share_controller.dart` (`desktopCapturer` でソースを列挙し、`createScreenShareTrack(WithAudio)` でトラックを作り、Wayland のポータル経由で事前に取得したトラックを扱い、`publishVideoTrack` で配信します)。
- UI: `lib/features/voice/ui/screen_share_picker_dialog.dart`, `lib/features/voice/ui/screen_share_settings_page.dart`。
- 設定: `lib/features/voice/broadcast_settings.dart`。`buildScreenSharePublishOptions` は、サイマルキャストをオフにし、`maintainResolution`、最大ビットレート 500〜15000 kbps、5〜60 fps を設定します。
- ソースのモデル: `lib/features/voice/voice_models.dart` の `VoiceScreenShareSource`。
- プラットフォームの判定: `lib/features/voice/voice_providers.dart`。
- 暗号化されたルームでは E2EE が有効になります (`VoiceController`)。
- flutter_webrtc は、`pubspec.yaml` の `dependency_overrides` でフォークに固定しています。

## 4. ユーザーの操作の流れ (PoC)

1. 開発者向けの設定「OBS (WHIP) 入力 (実験的)」をオンにします。
2. 画面共有の設定ページに、WHIP の URL (`http://127.0.0.1:<port>/whip`) とベアラートークン (コピーボタン付き)、OBS の推奨設定が表示されます。
3. OBS の「設定 > 配信」でサービスに「WHIP」を選び、URL とトークンを貼り付けます。エンコーダーは x264 かハードウェアの H.264 で、CBR、キーフレーム間隔 1〜2 秒、ビットレートはアプリの上限以下にします。
4. ボイスチャンネルに参加し、画面共有のピッカーを開いて「OBS (WHIP)」タブを選びます。状態として、OBS を待っている、接続済み (解像度と fps)、エラーのいずれかが表示されます。
5. OBS で配信を始めます (タブを開く前でも後でもかまいません)。最初のキーフレームが届くと、「共有を開始」が押せるようになります。
6. 共有を始めると、ストリームが画面共有として配信されます。止めると配信が止まり、WHIP のセッションは OBS が配信をやめるまで残ります。
7. OBS が止まると (DELETE リクエストか接続断)、画面共有が終わり、メッセージが表示されます。

## 5. 設計

### 5.1 新規ファイル

- `lib/features/voice/whip/whip_server.dart`: `dart:io` の `HttpServer` を `127.0.0.1` だけで待ち受けさせます。ポートは設定で変えられます。
  - `POST /whip`: `Authorization: Bearer <token>` を定数時間で比較して検証し、`Content-Type: application/sdp` を要求します。セッションは同時に 1 つだけ (使用中なら 409)。`WhipSessionFactory` でセッションを作り、SDP のアンサー、`Location: /whip/<sessionId>`、`Content-Type: application/sdp` を付けて 201 を返します。
  - `DELETE /whip/<sessionId>`: セッションを閉じて 200 を返します。
  - `PATCH`: 405 (トリクル ICE には対応しません)。`OPTIONS`: 許可するメソッドを付けて 204。
  - それ以外のリクエスト: 404 か 405。ボディのサイズは 64 KiB までにします。リクエストは fine レベルでログに残し、トークンは決して記録しません。
- `lib/features/voice/whip/whip_session.dart`: ICE サーバーなし、`max-bundle` の `RTCPeerConnection` を包みます。
  - オファーをリモートの description に設定し、映像は H.264 と AV1 を受け、音声は Opus を受けるよう `setCodecPreferences` をします。
  - アンサーを作り、ICE の候補を集め終わるまで待って (タイムアウト 2 秒)、ローカルの description を返します。
  - 映像と音声のトラックが届いたら (`onTrack`)、`EncodedRelay.create(pc, videoReceiver, audioReceiver: audioReceiver)` を呼びます。音声がなくても映像だけで動きます。
  - 状態のストリームとして、接続中、接続済み、配信中 (幅と高さ)、終了 (理由) を公開します。接続状態が failed か closed になったら、セッションを終えます。
- `lib/features/voice/whip/whip_models.dart`: 純粋な Dart のモデル (`WhipState`、ポートとトークンを持つ `WhipConfig`)。
- `lib/features/voice/whip/whip_settings.dart`: shared_preferences に保存します (有効かどうか、ポート、トークン)。トークンは 32 バイトの乱数を base64url にしたもので、機能を初めて有効にしたときに作ります。作り直す操作も用意します。
- `lib/features/voice/whip/whip_providers.dart`: サーバーを制御する Riverpod の `Notifier`。PoC では、機能が有効で、かつ通話に参加している間だけサーバーを動かします。
- `lib/features/voice/ui/screen_share_whip_tab.dart`: ピッカーのタブ。

### 5.2 既存ファイルの変更

- `voice_providers.dart`: `whipInputSupportedProvider` を足します。Linux で、`EncodedRelay.isSupported()` が true で、開発者向けの設定がオンのときに true になります。
- `voice_models.dart`: ソースのモデルに種類 (モニター、ウィンドウ、WHIP) を足すか、WHIP のソース用に別の型を作ります。
- `broadcast_settings.dart`:
  - `buildScreenShareCaptureOptions` は WHIP のソース ID (`whip-relay:<id>`) を受け付けます。カーソルと最大サイズは付けず、`captureScreenAudio` は true にします。
  - `buildScreenSharePublishOptions(settings, {bool passthrough, String codec = 'h264'})`: パススルーのときは、`videoCodec` を `h264` か `av1` にし、バックアップコーデックをオフにし、サイマルキャストはオフのまま `maintainResolution` にし、送信側がフレームを捨てないよう `maxBitrate` を 15000 kbps にします。`maxFramerate` は指定しません。AV1 では `scalabilityMode` に `L1T1` を指定します。音声はそのまま配信されるので、音声のビットレートは指定しません。
- `voice_screen_share_controller.dart`: WHIP で共有する経路を足します。WHIP のソースでトラックを作り、パススルー用のオプションで配信し、リレーが終わったら理由を付けて共有を止めます。Wayland のポータルの経路は WHIP では使いません。
- `screen_share_picker_dialog.dart`: 対応している環境では WHIP のタブを出します。フレームがネイティブなので、ローカルプレビューの代わりに状態のカード (統計から得た解像度、fps、ビットレート) を表示します。
- `screen_share_settings_page.dart`: WHIP の項目を足します (有効化、URL、トークン、ポート、OBS の推奨設定)。
- `voice_error_format.dart`: WHIP のエラーメッセージ (ポートが使用中、OBS が切断した、対応していないコーデック)。
- l10n: `lib/l10n/app_ja.arb` に新しいキーを足し、`lib/l10n/generated/` を生成し直します。
- `pubspec.yaml`: flutter_webrtc の override を、フォークのコミットに向けます。
- ドキュメント: `README.md` の機能の表とプラットフォームごとの制限を更新し、利用者向けの手順書 `docs/obs_whip.md` を書きます。

### 5.3 配信

- H.264 を必須にします。ネゴシエーションの結果が別のコーデックになったら、エラーにして止めます。
- E2EE はいつもどおり効きます。エンドツーエンドのテストで確かめます。
- PoC ではローカルプレビューを出しません。自分の画面共有のタイルにはプレースホルダーを表示します。
- `VideoEncoding.maxBitrate` は OBS のビットレート以上にします。統計でフレームの破棄が見えたら警告を出します。

### 5.4 ポートとセキュリティ

- `127.0.0.1` だけで待ち受けます。既定のポートはあまり使われない番号にし、設定で変えられるようにします。待ち受けに失敗したら、設定画面とピッカーにエラーを出します。
- ベアラートークンは必須で、トークンのないリクエストには 401 を返します。トークンはログに記録しません。
- セッションは 1 つだけ受け付け、機能が無効の間はリクエストを拒否します。

## 6. テスト

- `test/voice/whip_server_test.dart`: 認証、メソッド (POST は 201 と `Location`、DELETE は 200、PATCH は 405、不明なパスは 404)、Content-Type、ボディのサイズ制限、使用中の 409 を、ダミーの `WhipSessionFactory` で確かめます。
- `test/voice/whip_session_test.dart`: ダミーのピア接続で、コーデックの指定、ICE の候補集めの待機、接続状態の対応付け、映像トラックが届いたときのリレーの作成を確かめます。
- `test/voice/broadcast_settings_test.dart`: パススルー用の配信オプション (`h264`、サイマルキャストのオフ、バックアップコーデックのオフ)。
- `test/voice/voice_screen_share_controller_test.dart`: WHIP での共有の開始と停止、リレーが終わったときに共有が止まること。
- `test/voice/voice_screen_share_ui_test.dart`: WHIP のタブを出す条件、状態の表示、最初のキーフレームの後に開始ボタンが押せるようになること。
- 手動のエンドツーエンドの確認項目:
  - OBS 32、x264、1080p30、CBR 6000 kbps、キーフレーム間隔 1 秒で、E2EE のルームにいる sardry (Linux) へ送る。
  - Element Call (Chrome と Firefox) と Element X (Android) でストリームが再生される。
  - sardry の CPU 使用率が低いままで、getStats の `encoderImplementation` が PassthroughH264 になっている。
  - あとから参加した視聴者の待ち時間が、キーフレーム間隔を超えない。
  - OBS を止めると画面共有が終わる。
  - ネットワークを絞った状態 (`tc`) でも、キーフレームのところで映像が復帰する。

## 7. タスクと完了条件

| # | タスク | 完了条件 |
|---|---|---|
| S1 | flutter_webrtc を、パッチを当てた libwebrtc のビルドを使うフォークに更新し、回帰テストをする | Linux で通話と画面共有が動く |
| S2 | `whip_server` とテスト | テストが通る |
| S3 | `whip_session` と `EncodedRelay` をつなぐ | OBS が接続し、リレーの統計にフレームが現れる |
| S4 | 画面共有の制御と配信オプション | Element Call にストリームが映る |
| S5 | UI (タブ、設定) と l10n | UI のテストが通る |
| S6 | エンドツーエンドの確認項目とドキュメント | 確認項目をすべて終える |

## 8. リスク

| リスク | 対策 |
|---|---|
| livekit_client がトラックごとのコーデックの指定を許さない、またはバックアップコーデックが邪魔をする | `VideoPublishOptions.videoCodec` と `backupVideoCodec` の挙動を確認する |
| AV1 の既定のスケーラビリティモード (`L3T3_KEY` など) がパススルーと合わない | パススルーのときは `scalabilityMode` を `L1T1` にする。合わない設定ではパススルーのエンコーダーが初期化を拒否する |
| Element Call や Element X が、ネゴシエーションされたプロファイルで H.264 High をデコードできない | エンドツーエンドのテストで確かめ、必要なら OBS で baseline か main のプロファイルを使うよう案内する |
| OBS が PLI を無視するため、あとから参加した視聴者が待たされる | 許容する。キーフレーム間隔 1〜2 秒を推奨する |
| ビットレートに追従できないため、ネットワークが混むとフレームが捨てられる | 控えめなビットレートの CBR を推奨し、警告を出す |
| ポートの競合 | ポートを設定で変えられるようにし、分かりやすいエラーを出す |

## 9. スコープ外とあとの作業

- 複数の音声トラックや、Opus 以外の音声 (AAC など)。
- Windows への対応。
- サイマルキャストのパススルー (OBS の rid レイヤー)。
- HEVC のパススルーと、AV1 の複数レイヤー (L1T1 以外)。

## 10. 未決事項

- 既定のポート番号。
- サーバーを動かす期間 (機能が有効な間ずっとか、通話中だけか)。
- 2 つ目のセッションの扱い (拒否するか、置き換えるか)。
- PoC の後、開発者向けの設定なしで機能を提供するかどうか。
