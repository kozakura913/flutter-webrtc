# OBS WHIP 入力: flutter_webrtc フォークの作業計画

関連ドキュメント: `libwebrtc_patch_plan.md` (パッチで運用する libwebrtc), `sardry_plan.md` (sardry アプリ)

## 1. 目的とスコープ

- リレーの処理をプラグイン側に置き、libwebrtc のパッチを汎用の部品だけに保ちます。
- リレーを Dart に公開し、`getDisplayMedia` からリレーのトラックを作れるようにします。これで livekit_client を変えずに済みます。
- libwebrtc のパッチとそのビルドのしかけを、このフォークの中に置きます。追従するリポジトリを増やさないためです。
- PoC のスコープ: Linux x64 のみ。

## 2. 現状

- リポジトリは `kozakura913/flutter-webrtc` です (`4ster1sk/flutter-webrtc` のフォーク)。sardry は `pubspec.yaml` の `dependency_overrides` で `74d6b14` に固定しています。
- ネイティブのコード: `common/cpp` (共通)、`linux/`、`windows/`。メソッドの振り分けは `common/cpp/src/flutter_webrtc.cc` です。
- libwebrtc のダウンロード: `third_party/CMakeLists.txt` が `third_party/libwebrtc_version.ini` から `binary_version` と `download_url` を読み、`<download_url>/<binary_version>/libwebrtc-<os>-<arch>-release.zip` を組み立てます。Windows と Linux は同じ URL を使い、zip はファイル名だけでキャッシュされます。
- `getDisplayMedia`: `FlutterScreenCapture::GetDisplayMedia` が `video.deviceId.exact` を `source_id` として読みます。
- `GetRtpReceiverById` があり (FrameCryptor で使っています)、`receiverId` は `flutter_peerconnection.cc` が返します。
- このフォークには RNNoise、音声のループバック、Wayland の画面キャプチャのパッチがすでに入っていて、今回の作業とはぶつかりません。

## 3. ブランチ

- `whip-relay-poc` (`74d6b14` から作成)。必要に応じて、フォークの main に rebase します。

## 4. 変更内容

### 4.1 OS ごと、リリースごとの libwebrtc

- `libwebrtc_version.ini`: 省略できるキー `binary_version_linux`、`download_url_linux`、`sha256_linux` を足します (`_windows` も同様)。ない場合は共通のキーを使います。
- Linux はこのフォークの Release を指します (例: `https://github.com/kozakura913/flutter-webrtc/releases/download`、バージョン `m150.7871.09-p1`)。Windows は上流のビルドのままです。
- キャッシュする zip と展開先のディレクトリ名にバージョンを含め、バージョンを変えたら再ダウンロードされるようにします。

### 4.2 ビルド時の機能フラグ

- CMake のオプションとコンパイル定義 `FLUTTER_WEBRTC_ENCODED_RELAY` を足します (PoC では Linux で ON)。`rtc_encoded_relay.h` とパッチで足した API を使うコードは、これが定義されたときだけコンパイルします。上流の libwebrtc に対する Windows のビルドには影響しません。
- 実行時の確認: 機能がコンパイルされていなければ、`encodedRelayIsSupported` は false を返します。

### 4.3 ネイティブのリレー (`common/cpp/src/flutter_encoded_relay.cc`)

リレーはプラグイン側で実装し、使うのはパッチが足した汎用の部品だけです:

| メソッド | 引数 | 戻り値 | 動作 |
|---|---|---|---|
| `encodedRelayIsSupported` | なし | `bool` | 機能がコンパイルされているか |
| `createEncodedRelay` | `peerConnectionId`, `receiverId`, `audioReceiverId` (省略可) | `{relayId}` | レシーバーを探して種類を確かめ、`CreateCustomVideoSource` とカスタム音声ソースを作り、パッチ 01 のオブザーバーを設定して、リレーを保存する |
| `encodedRelayGetStats` | `relayId` | `{frames, keyFrames, dropped, width, height, codec, audioPackets, audioDropped}` | 統計を返す |
| `encodedRelayRequestKeyFrame` | `relayId` | なし | `RequestKeyFrame` を呼ぶ (今の OBS は無視する) |
| `disposeEncodedRelay` | `relayId` | なし | オブザーバーを外し、このソースから作ったトラックを終了させる |

- `OnEncodedVideoFrame`: H.264 と AV1 以外はログに残して捨てます。最初のキーフレームが来るまではフレームを捨てます。H.264 で幅か高さが 0 なら SPS を解析し、AV1 では OBU を解析してキーフレームとシーケンスヘッダーの解像度を得ます。`CreateEncoded` (パッチ 02) で `RTCVideoFrame` を作り、`source->OnCapturedFrame` で流します。
- `OnEncodedAudioFrame`: Opus 以外は捨てます。TOC から長さを求め、10ms のキャリアに分けてキューに入れ、専用のスレッドが 10ms ごとにカスタム音声ソースへ流します。パケットが来ない間は push しないので、送信側のタイムスタンプも進みません。
- 統計: 受け取ったフレーム数、キーフレーム数、捨てたフレーム数、音声パケット数と捨てた数、コーデック名を数え、`resolutionChanged` 用に解像度を覚えておきます。
- イベント: リレーごとの EventChannel `FlutterWebRTC/encodedRelayEvent<relayId>` で、`firstKeyFrame {codec}`、`resolutionChanged {width, height}`、`ended` を送ります。ネイティブのコールバックは、いったんプラットフォームスレッドにポストしてから送ります。
- 後始末: 接続が閉じたとき、または破棄されたとき (`peerConnectionClose`、`peerConnectionDispose`) に、その接続に紐づくリレーを破棄します。

### 4.4 リレーからの getDisplayMedia

- `source_id` が `whip-relay:` で始まる場合、`factory->CreateVideoTrack(relay->source(), uuid)` で映像トラックを作ってローカルトラックとして登録します。戻り値は通常の `getDisplayMedia` と同じ形にします。
- `audio` が指定され、リレーに音声レシーバーがあれば、カスタム音声ソースから音声トラックも作って返します。音声がなければログに残して映像だけを返します。
- `cursor`、`maxWidth`、`maxHeight` は無視し (パススルーでは縮小できない)、指定されたらログに残します。
- リレーが終わったら、既存の画面共有の終了通知 (`f00e54f` で追加) でトラックの終了を伝えます。
- レンダラー: リレーのフレームはネイティブで符号化済みで、`ToI420()` は nullptr を返します。`FlutterVideoRenderer` はクラッシュせずにこうしたフレームを読み飛ばす必要があります。

### 4.5 Dart の API

新規ファイル `lib/src/native/encoded_relay_impl.dart` を作り、`lib/flutter_webrtc.dart` から export します:

```dart
class EncodedRelay {
  static Future<bool> isSupported();
  static Future<EncodedRelay> create(
    RTCPeerConnection pc,
    RTCRtpReceiver receiver, {
    RTCRtpReceiver? audioReceiver,
  });
  String get id;
  // livekit_client に画面共有のソース ID として渡す
  String get displaySourceId => 'whip-relay:$id';
  Stream<EncodedRelayEvent> get events;
  Future<EncodedRelayStats> getStats();
  Future<void> requestKeyFrame();
  Future<void> dispose();
}

sealed class EncodedRelayEvent {}
class EncodedRelayFirstKeyFrame extends EncodedRelayEvent { final String codec; }
class EncodedRelayResolutionChanged extends EncodedRelayEvent { final int width, height; }
class EncodedRelayEnded extends EncodedRelayEvent {}
```

- `EncodedRelayStats` は `codec`、`audioPackets`、`audioDropped` も返します。

- `peerConnectionId` と `receiverId` は、ネイティブ実装のクラスから取ります。
- Linux 以外では、`isSupported()` は false を返し、`create` は `UnsupportedError` を投げます。

### 4.6 このリポジトリに置くパッチとビルドのしかけ

- `third_party/libwebrtc/VERSIONS`、`third_party/libwebrtc/patches/` (01〜04 と `core/`)、`third_party/libwebrtc/scripts/` (段階 A、段階 B、verify) を置きます。中身は `libwebrtc_patch_plan.md` に書いています。
- `VERSIONS` の `artifact_tag` は、段階 B だけをやり直したときの zip のタグです。バンドルの `release_tag` と分けておくことで、段階 A を作り直さずに済みます。
- このリポジトリの 2 つのワークフロー `libwebrtc-bundle.yml` と `libwebrtc-build.yml` で、バンドルと Release 用の zip を作ります。
- `libwebrtc_version.ini` には、プラグインと Release を一緒に上げる必要があることを書いておきます。

## 5. テスト

- `EncodedRelay` の Dart の単体テスト: メソッドチャネルをモックし、メソッド名、引数名、エラーの対応付け、イベントの解析を確認します。
- example アプリの手動テスト用ページ: 1 つのプロセス内でのループバック。PC1 が画面キャプチャから H.264 (OpenH264) とシステム音声を Opus で送り、PC2 のレシーバーで `EncodedRelay` を作り、`getDisplayMedia(whip-relay:..., audio: true)` でリレーのトラックを作って PC3 から PC4 へ送り、描画します。sardry と OBS なしで試せます。AV1 はこのビルドにエンコーダーがないため、OBS を使って手動で確かめます。
- 可能なら、Linux の xvfb 上でこのループバックを integration test として動かします。
- ネイティブの処理とパッチの動作は、`libwebrtc_patch_plan.md` のラッパーのスモークテストで確かめます。

## 6. タスクと完了条件

| # | タスク | 完了条件 |
|---|---|---|
| F1 | OS ごと、リリースごとの libwebrtc のダウンロードと、バージョン付きのキャッシュ | Linux はこのフォークの zip を落とし、Windows は変わらない |
| F2 | リレー、`getDisplayMedia` の分岐、Dart の API | example のループバックのページでリレーのストリームを送れる |
| F3 | イベント、dispose、終了通知 | リレーが終わるとトラックも終わる |
| F4 | 単体テスト | テストが通る |
| F5 | sardry を新しい ref に固定 | sardry がこのフォークでビルドできる |

## 7. リスク

| リスク | 対策 |
|---|---|
| livekit_client がソース ID を別の形で渡すかもしれない | デスクトップで `ScreenShareCaptureOptions` が制約 (`deviceId.exact`) に変換される形を確認する |
| Windows のビルドが壊れる | 機能フラグで分ける。CI で Windows もビルドし続ける |
| ネイティブのフレームでレンダラーがクラッシュする | `ToI420()` が nullptr を返すフレームは読み飛ばす。sardry では WHIP のローカルプレビューを出さない |
| プラグインと libwebrtc の組み合わせがずれる | バージョン付きの ini のエントリと、起動時の libwebrtc のバージョンのログ |

## 8. 未決事項

- イベントを、リレーごとの EventChannel にするか、既存の共通のイベントチャネルにするか。
- PoC のコードを、上流の flutter-webrtc に提案できる形に保つかどうか。
