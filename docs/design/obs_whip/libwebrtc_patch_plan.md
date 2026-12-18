# OBS WHIP 入力: libwebrtc をフォークせずパッチで運用する計画

関連ドキュメント: `flutter_webrtc_fork_plan.md` (flutter_webrtc フォーク), `sardry_plan.md` (sardry アプリ)

## 1. 目的とスコープ

目的は、追従するリポジトリを増やさずに、OBS Studio の H.264 または AV1 の映像と Opus の音声を、どちらもデコードも再エンコードもせずに画面共有として LiveKit に転送することです。

この計画では libwebrtc をフォークしません。上流のリポジトリをピン留めし、ビルド時に小さなパッチを当てて `libwebrtc.so` を作ります。追従するのは、すでに維持している flutter_webrtc のフォーク 1 つだけになります。

PoC のスコープ:

- Linux x64 のみ。映像は H.264 と AV1、音声は Opus を対象にします。
- 受信側でデコードせず、送信側でエンコードしません。
- ビルドはすべて GitHub Actions の標準ランナーで実行します。
- パッチは上流に提案できる形にし、取り込まれたら 1 つずつ外せるよう、別々のファイルにしておきます。

対象外: Windows、arm64、サイマルキャストのパススルー、H.265 のパススルー、AV1 の複数レイヤー (L1T1 のみ)。

## 2. 本計画の根拠となる調査結果

**上流のラッパーがすでに提供しているもの** (`webrtc-sdk/libwebrtc-wrapper` @ `030d6cb` で確認済み。このアプリが使っている m150 のビルド済みバイナリのコミットです):

- `RTCPeerConnectionFactory::CreateCustomVideoSource(label, constraints)` と `RTCVideoSource::OnCapturedFrame(frame)` (PR #138 で追加)。カスタムの映像ソースに外からフレームを流せて、カメラや画面キャプチャのソースと同じアダプターとブロードキャスターを通ります。
- `RTCVideoSource::AddProcessor` / `RTCVideoProcessor` (PR #157)。
- これらは今のビルド済みバイナリにも入っています (`8bf957a` は `030d6cb` の祖先です)。

**上流のラッパーが提供していないもの:**

- `RTCRtpReceiver::SetDepacketizerToDecoderFrameTransformer` は `include/rtc_rtp_receiver.h` でコメントアウトされたままです (main でも同じ)。libwebrtc 本体には実装があり、E2EE の FrameCryptor が受信側で同じ仕組みを使っています (`src/rtc_frame_cryptor_impl.cc:88`)。
- `RTCVideoFrame` は I420 か ARGB の画素しか運べません (`include/rtc_video_frame.h`)。符号化済みデータを載せる型がありません。
- 映像エンコーダーのファクトリは `RTCPeerConnectionFactoryImpl` の中で作られます (`CreateBuiltinVideoEncoderFactory`)。外から差し替えたり包んだりできません。

**libwebrtc のネイティブバッファの扱い** (`webrtc-sdk/webrtc` @ `bcc1cac333` で確認済み):

- `video/video_stream_encoder.cc:2115`: バッファが `kNative` で、エンコーダーが `supports_native_handle` を返すときは、クロップと縮小をしません。
- ラッパーのキャプチャラー `webrtc::internal::VideoCapturer::OnFrame` (`src/internal/video_capturer.cc`) は必ずビデオアダプターを通し、縮小が必要なときは `frame.video_frame_buffer()->ToI420()` と `ScaleFrom` を呼びます。符号化済みのバッファでは nullptr を参照してしまいます。このためパッチで、これらのフレームはアダプターを通さないようにする必要があります。

**OBS の WHIP 出力** (obs-studio main, 2026-12-16 時点): コーデックは H.264/HEVC/AV1 と Opus です。`bf=0` と `repeat_headers=true` を強制します。送信には libdatachannel を使い、NACK には応答しますが PLI は処理しないため、キーフレームは設定したキーフレーム間隔でしか届きません。rid によるサイマルキャストには対応しています。

**今のビルドで作っていて、このアプリには要らないもの** (webrtc-build `scripts/build.py:917-`): arm64、テスト (`rtc_include_tests=true` と `libwebrtc_cpp_api_unittests` ターゲット)、AV1 エンコーダー (`enable_libaom=true`)、H.265 (`rtc_use_h265=true`)。

## 3. 全体設計

上流の 3 つのリポジトリはピン留めし、CI のビルド時にパッチを当てます。フォークは作りません。

| 上流 | ピン留め先 | 用途 |
|---|---|---|
| `webrtc-sdk/webrtc` | `bcc1cac333` (m150) | WebRTC の本体、コーデック、third_party |
| `webrtc-sdk/libwebrtc-wrapper` | `030d6cb` | libwebrtc の C++ API 層と、このアプリのパッチの適用先 |
| `webrtc-sdk/webrtc-build` | `3029d2c` | ビルド用のスクリプト (同期、apt、パッケージ作成) を道具として使う |

```
flutter_webrtc フォーク (追従するのはこのリポジトリだけ)
  third_party/libwebrtc/
    VERSIONS                 ピン留めした SHA、パッチのハッシュ、gn args、clang のリビジョン、sysroot
    patches/                 01〜03 (ラッパー) と core/ (webrtc 本体)
    scripts/stage_a.py       同期、gn gen、ninja、バンドルのパッケージ作成
    scripts/stage_b.py       パッチを当てたラッパーをコンパイルし、libwebrtc.so をリンク
    scripts/verify.py        シンボルの比較、スモークテスト
  .github/workflows/
    libwebrtc-bundle.yml     段階 A (手動)
    libwebrtc-build.yml      段階 B (third_party/libwebrtc の変更時)

ピン留めした上流のチェックアウト + パッチ
  -> 段階 A: libwebrtc_bundle.a、libc++ の .a、ヘッダー、記録したフラグ  (Release: m150.7871.09-pN)
  -> 段階 B: libwebrtc.so                                            (Release: 同じタグ)
  -> third_party/libwebrtc_version.ini で Linux だけそのタグを指す
```

- 段階 A は重く、めったに動かしません (数時間かかり、webrtc のコミット、本体へのパッチ、gn args のどれかを変えたときだけです)。
- 段階 B は軽く (数分)、ラッパーのパッチを変えるたびに CI と手元で動きます。
- 上流のラッパーをビルドするのに必要な既存のパッチ (`custom_audio_source_m150`、`add_libwebrtc_build_target`、`fix_desktop_capture_compile`) は、そのまま当てます。

## 4. パッチの中身

パッチは `third_party/libwebrtc/patches/` の下に、それぞれ別のファイルとして置きます。リレーの処理は flutter_webrtc のフォーク側に置くので、パッチは汎用の部品だけになります。

| パッチ | 対象 | 行数の目安 | 上流への提案のしやすさ |
|---|---|---|---|
| `core/add-webrtc-bundle-target.patch` | webrtc の `BUILD.gn` | 60 行 | ビルド専用で、上流には不要 |
| `01-receiver-encoded-frames.patch` | ラッパーの `RTCRtpReceiver` | 50 行 | 高い (コメントアウトされたフックを有効にするだけ) |
| `02-encoded-video-frame.patch` | ラッパーの `RTCVideoFrame` と `VideoCapturer` | 180 行 | 高い (`CreateCustomVideoSource` の自然な拡張) |
| `03-passthrough-video-encoder.patch` | ラッパーのエンコーダーファクトリ | 380 行 | 中くらい (設計の議論が要る) |
| `04-passthrough-audio-encoder.patch` | ラッパーの音声エンコーダーファクトリ | 470 行 | 中くらい (キャリア方式が独特) |

### 4.1 パッチ 01: レシーバーから符号化済みフレームを取り出す

- `include/rtc_rtp_receiver.h` に、オブザーバーのインターフェースと 2 つのメソッドを足します。

```cpp
class RTCEncodedVideoFrameObserver {
 public:
  virtual void OnEncodedVideoFrame(const uint8_t* data, size_t size,
                                   bool is_key_frame, int width, int height,
                                   uint32_t rtp_timestamp_us,
                                   int64_t h264_profile_level_id) = 0;
 protected:
  virtual ~RTCEncodedVideoFrameObserver() {}
};

// RTCRtpReceiver に追加する
virtual void SetEncodedVideoFrameObserver(
    RTCEncodedVideoFrameObserver* observer) = 0;
virtual void RequestKeyFrame() = 0;  // GenerateKeyFrame() に転送する
```

- 実装は `FrameTransformerInterface` のサブクラスで、オブザーバーを呼び、`OnTransformedFrame` は呼びません。`rtp_receiver_->SetFrameTransformer(...)` で設定します。デコーダーには何も渡らないので、デコードは起こりません。
- 注意: libwebrtc ではレシーバーに付けられるトランスフォーマーは 1 つだけなので、同じレシーバーで E2EE の受信側トランスフォーマーと併用できません。WHIP の受信には E2EE がないので問題ありませんが、この制約をヘッダーに書き、その接続で E2EE が有効になったらエラーをログに残します。
- H.264 だけを受け付け、ほかのコーデックはログに残して捨てます (オブザーバー側、つまりプラグインで行います)。

### 4.2 パッチ 02: 符号化済みデータを運ぶフレーム

- `include/rtc_video_frame.h`:

```cpp
LIB_WEBRTC_API static scoped_refptr<RTCVideoFrame> CreateEncoded(
    const uint8_t* annexb, size_t size, int width, int height,
    bool is_key_frame, VideoRotation rotation);
virtual bool is_encoded() const { return false; }
```

- 実装は、Annex B のバイト列を保持する `kNative` 型の `EncodedVideoFrameBuffer` です。`VideoFrameBufferImpl` はすでに任意の `webrtc::VideoFrameBuffer` を包めるので、追加するだけで済みます。
- `DataY()`、`DataU()`、`DataV()` は nullptr を返し、`ConvertToARGB` は -1 を返し、`is_encoded()` は true を返します。
- `src/internal/video_capturer.cc`: `OnFrame` の先頭で、バッファが `kNative` (または `is_encoded()` が true) なら `DeliverFrame(frame)` を呼んで、ビデオアダプターを通さずに返します。これで 2 節に書いた `ToI420()` のクラッシュを避け、符号化済みフレームが縮小されるのを防ぎます。
- 幅か高さが 0 のときは、`webrtc::H264::ParseSps` (`common_video/h264/sps_parser`) で SPS を解析して補います。
- `RTCVideoSource::OnCapturedFrame` は変更しません。すでにバッファをコピーせずに転送しています。

### 4.3 パッチ 03: パススルー用のエンコーダー

- `webrtc::VideoEncoder` を実装し、符号化済みのバッファをそのまま `EncodedImage` として返す `PassthroughVideoEncoder`:
  - `InitEncode`: H.264 の単一ストリーム (`numberOfSimulcastStreams <= 1`) だけを受け付けます。それ以外はログを残して失敗させます。
  - `Encode`: 符号化済みのバッファが必須です。バイト列を、フレームの大きさ、キーかデルタか、RTP タイムスタンプ、キャプチャ時刻、H.264 の `NonInterleaved` の `CodecSpecificInfo` を持つ `EncodedImage` に詰めて、`OnEncodedImage` を呼びます。
  - `GetEncoderInfo`: `implementation_name` は "PassthroughH264"、`supports_native_handle=true`、`has_trusted_rate_controller=true`、`is_hardware_accelerated=true`、`scaling_settings=kOff`、`requested_resolution_alignment=1`、`supports_simulcast=false`。
  - `SetRates`: 目標ビットレートが 0 の間 (レイヤーが止められたとき) はフレームを捨てます。入力の実測値が一定時間にわたって目標を超えたら、次のキーフレームまでフレームを捨てます。閾値は PoC の中で調整します。
  - キーフレームの要求は数えてログに残すだけにします。OBS は PLI を無視するので、PoC では転送しません。
- builtin のファクトリ (または Intel MSDK のファクトリ) を包み、パススルー用の H.264 のフォーマット (Constrained Baseline と High の `profile-level-id`、`packetization-mode=1`、OpenH264 との重複なし) を足して、切り替え式のエンコーダーを返す `PassthroughVideoEncoderFactory`。
- 切り替え式のエンコーダーは、最初のフレームが符号化済みのバッファのときだけパススルーを使い、それ以外は builtin のエンコーダーを使います。マイクと VP8 の画面共有の配信は変わりません。
- `rtc_peerconnection_factory_impl.cc` で、今作っているファクトリを包みます。

### 4.4 パッチ 03 の AV1 対応

**AV1 の受信。** レシーバーの AV1 デパケットライザーは、各 OBU がサイズを持つビットストリームを渡しますが、キーフレームの判定はアグリゲーションヘッダーの N ビットだけです。OBS が使う libdatachannel は、シーケンスヘッダーを含むパケットにしか N ビットを立てません。そこでプラグインは OBU の並びも解析します。フレームヘッダーの OBU、またはフレーム OBU の `frame_type` が `KEY_FRAME` ならキーフレームとし、シーケンスヘッダーから `max_frame_width` と `max_frame_height` を取ります。OBS はキーフレームごとにヘッダーを繰り返すので、リレーを始めた時点で解像度が分かります。

**AV1 の送信。** このビルドには AV1 エンコーダーがないため、ファクトリは対応フォーマットに `AV1Profile0` を足し、パススルーのエンコーダーは `CreateEncoded` で作ったフレームだけを受け付けます。AV1 には WebRTC のコーデック固有情報がないので、依存関係記述子は `generic_frame_info` から作り、キーフレームには L1T1 の `template_structure` を付けます。`InitEncode` はサイマルキャストと L1T1 以外のスケーラビリティモードを拒否するので、配信側で L1T1 を指定する必要があります。

### 4.5 パッチ 04: Opus のキャリア

**Opus の受信。** 音声レシーバーのトランスフォーマーは、デパケット化されたペイロードと MIME タイプ (`audio/opus`) を受け取ります。プラグインは TOC からパケット長を求め、10ms 単位のキャリアに切ります。キャリアは 48kHz モノラルの int16 480 サンプルで、12 バイトのヘッダー (マジック値 `WRAP`、バージョン、連番、チャンクの番号と総数、長さ、チェックサム) のあとに最大 948 バイトの Opus パケットを入れます。

**Opus の送信。** カスタム音声ソースが 10ms ごとにキャリアを 1 つ流します。`PassthroughAudioEncoder` はパケットを組み立て直し、先頭のキャリアの RTP タイムスタンプでそのまま出力します。ヘッダーのないサンプル (マイクやミュートしたトラック) は builtin の Opus エンコーダーに渡すので、ほかの配信は今までどおりです。キャリアはオーディオコーディングモジュールを通っても壊れてはいけないため、48kHz モノラルと 10ms の push にしています。OBS の 20ms パケットは 2 つのキャリアになります。ペーサーは最大 10ms の遅延を足し、キューは 1 秒で打ち切ります。

### 4.6 フレームの流れ

```
OBS --WHIP (H.264/AV1 + Opus)--> WHIP サーバー (sardry, 127.0.0.1)
  --> 受信 PC (flutter_webrtc の Dart API)
      映像レシーバー --(パッチ 01 のオブザーバー)--> プラグインのリレー
          --> RTCVideoFrame::CreateEncoded (パッチ 02)
          --> カスタム映像ソース (CreateCustomVideoSource + OnCapturedFrame)
      音声レシーバー --(パッチ 01 のオブザーバー)--> プラグインのリレー
          --> 10ms の PCM キャリア (パッチ 04 のヘルパー)
          --> カスタム音声ソース
  --> LiveKit の publisher PC の送信側
      VideoStreamEncoder --(パッチ 03)--> EncodedImage をそのまま
      ACM --(パッチ 04)--> Opus パケットをそのまま
      --> FrameCryptor (E2EE) --> packetizer --> ネットワーク
```

## 5. 段階 A: バンドルのビルド

### 5.1 スクリプト (`third_party/libwebrtc/scripts/stage_a.py`)

1. ピン留めした上流の `webrtc-build` を一時ディレクトリに clone し、その同期の処理 (`scripts/build.py sync`) と `scripts/apt_install_x86_64.sh` を使います。コマンドの再利用が面倒なら、同期の処理を写します。どちらでも、出所をファイルの先頭に書きます。
2. ピン留めしたラッパーのチェックアウトから、ラッパー自身の本体パッチを当て、続けて `patches/core/add-webrtc-bundle-target.patch` を当てます。
3. 5.2 の引数で `gn gen` を実行し、`ninja webrtc_bundle libc++ libc++abi libwebrtc` を動かします (最後の 1 つは参照用です)。
4. フラグを取り出し、バンドルを書き出します (5.4)。

### 5.2 gn args

上流の `build_libwebrtc` の Linux 用の引数を起点に、次を変えます:

- `rtc_include_tests=false`、`libwebrtc_cpp_api_unittests` は作らない、`target_cpu="x64"` のみ。
- `is_debug=false`、`symbol_level=0`、`use_custom_libcxx=true`、`rtc_use_h264=true`、`ffmpeg_branding="Chrome"`、`rtc_use_pipewire=true`、`rtc_use_x11=true`、`rtc_libvpx_build_vp9=true`、`use_rtti=true`、`rtc_enable_protobuf=false` は維持します。
- 初回の計測の後に外す候補: `enable_libaom=false` (AV1 エンコーダー) と `rtc_use_h265=false`。AV1 のデコード (dav1d) は既定で残します。
- `--export-compile-commands` も付けます。

### 5.3 バンドル用の GN ターゲット (`patches/core`)

`rtc_static_library("webrtc_bundle")` を `complete_static_lib = true` で作り、deps はラッパーの `libwebrtc` ターゲットと同じにします。あわせて libc++ と libc++abi の静的ライブラリも作ります。deps の一覧は、2 つのターゲットが import する `.gni` で 1 回だけ定義します。

### 5.4 記録する情報と構成

```
webrtc-bundle-linux-x64/
  VERSIONS              上流の SHA、パッチのハッシュ、gn args、clang のリビジョン、sysroot
  lib/libwebrtc_bundle.a, libc++.a, libc++abi.a
  include/webrtc/...    webrtc のソースツリーの *.h すべて
  include/gen/...       生成されたヘッダー
  include/third_party/  abseil, libyuv, boringssl, libc++ (__config_site 付き), libjpeg_turbo
  flags/compile.json    defines、相対のインクルードディレクトリ、cflags、cflags_cc
  flags/link.json       ldflags、libs、バージョンスクリプト
  reference/libwebrtc.so  段階 A で作った、パッチを当てていないラッパー
  LICENSES/
```

- `compile_commands.json` からラッパーのソース 1 つのコンパイルコマンドを、`ninja -t commands` から `libwebrtc.so` のリンクコマンドを取り出します。絶対パスは相対パスに書き換えます。
- Chromium clang のリビジョンと、sysroot のエントリとハッシュを記録します。
- `.tar.zst` でまとめます。GitHub の Release アセットは 1 ファイル 2 GB までなので、サイズを測って必要なら分割します。
- flutter_webrtc の CMake が値からダウンロードのパスを組み立てるので、Release のタグは `binary_version_linux` の値 (例: `m150.7871.09-p1`) と一致させます。

### 5.5 ワークフロー (`.github/workflows/libwebrtc-bundle.yml`)

- `workflow_dispatch`、`runs-on: ubuntu-latest`、`timeout-minutes: 360`。
- ディスクを空けます (`/usr/local/lib/android`、`/usr/share/dotnet`、`/opt/ghc`、`/opt/hostedtoolcache/CodeQL`、Docker のイメージ)。作業場所は `/mnt` にして、前後で `df -h` をログに残します。
- バンドルを Releases にアップロードし、ログと `.ninja_log` を artifact にします。
- 長いステップの進捗が見えるよう、120 秒ごとの heartbeat を残します。

### 5.6 初回の実行で測るもの

同期、gn、ninja の時間。`/` と `/mnt` のディスク使用量のピーク。リンク時のメモリのピーク。`.ninja_log` から見たディレクトリごとのコンパイル時間 (webrtc の本体と、libaom、libvpx、FFmpeg、OpenH264、dav1d、BoringSSL の比較)。バンドルのサイズ (非圧縮と圧縮後)。

## 6. 段階 B: パッチを当てたラッパーのビルド

### 6.1 スクリプト (`third_party/libwebrtc/scripts/stage_b.py`)

1. `VERSIONS` を読み、バンドルと、ピン留めした Chromium clang と sysroot をダウンロードします (`~/.cache/sardry-webrtc/` にキャッシュします)。
2. ピン留めした上流のラッパーをチェックアウトし、`01`、`02`、`03` を当てます。
3. `flags/compile.json` をそのまま使って、ラッパーのソース (`BUILD.gn` の `libwebrtc` ターゲットと同じ一覧) をコンパイルします。
4. バンドルのライブラリと `flags/link.json` で `libwebrtc.so` をリンクし、`LIB_WEBRTC_API` のシンボルだけを公開します。
5. flutter_webrtc の CMake を変えずに済むよう、上流と同じ構成 (`linux-x64-release/lib/libwebrtc.so`、`include/`、`LICENSE`) で `libwebrtc-linux-x64-release.zip` にまとめます。

### 6.2 ワークフロー (`.github/workflows/libwebrtc-build.yml`)

- `third_party/libwebrtc/**` を触った push と pull request、および `workflow_dispatch` で動かします。
- `VERSIONS` をキーにして、バンドル、clang、sysroot を actions/cache に保存します。
- ビルド、`verify.py`、スモークテストを実行し、artifact をアップロードします。タグを push したら Releases に公開します。

### 6.3 検証 (`verify.py`)

- パッチを当てていないラッパーから作った `libwebrtc.so` の公開シンボルは、`reference/libwebrtc.so` と一致する必要があります。パッチ 01〜03 を当てた後は、新しい API の分だけ違うはずです。
- `ldd` と `nm -u` で、想定外の依存が出ないこと。
- ヘッドレスのスモークテスト: ファクトリと 2 つのピア接続を作ってループバックでつなぎ、映像と音声を送ってフレームが届くことを確認します。続いてパススルーのループバックテスト: PC1 が H.264 (OpenH264) と Opus を送り、PC2 でパッチ 01〜04 を通し、PC4 がデコードします。`encoderImplementation` が PassthroughH264 か PassthroughAV1 であること、PC2 の映像の `framesDecoded` が 0 であること、PC2 の音声の `totalSamplesReceived` が 0 であること、PC4 で音声が再生されること、E2EE を有効にしても同じ結果になることを確認します。AV1 はこのビルドにエンコーダーがないため、OBS などの外部の送信元と手動で確かめます。
- 関門: パッチ 01〜03 を足す前に、パッチを当てていないラッパーでビルドとこの検証を通し、その `.so` で sardry の回帰テストにも通ること。

## 7. 上流への提案と、しかけが不要になる道

- まず `01` (libwebrtc にあるものを有効にするだけ) を提案し、次にカスタム映像ソースの拡張として `02`、そのあと `03` を提案します。
- 上流のリリースに取り込まれたら、パッチのファイルを消し、`VERSIONS` の SHA を上げ、`libwebrtc_version.ini` を上流のリリースに向けます。段階 A と段階 B は不要になります。
- パッチは別々のファイルのままにして、どれか 1 つだけ先に外せるようにします。

## 8. タスクと完了条件

| # | タスク | 完了条件 |
|---|---|---|
| C1 | `patches/core/add-webrtc-bundle-target.patch` | `libwebrtc_bundle.a` と libc++ の `.a` ができる |
| A1 | `stage_a.py` と `libwebrtc-bundle.yml` | ubuntu-latest で 6 時間以内にバンドルができる |
| A2 | `VERSIONS`、フラグの記録、パッケージ作成、Release `m150.7871.09-p1` | タグからバンドルをダウンロードできる |
| A3 | 計測レポート | 時間、ディスク、メモリ、コーデックごとの内訳が記録されている |
| B1 | パッチを当てていないラッパーでの `stage_b.py` | `libwebrtc.so` が手元と CI でビルドできる |
| B2 | `verify.py`、スモークテスト | シンボルが参照用と一致し、ループバックのスモークテストが通る |
| B3 | 新しい `.so` での sardry の回帰テスト | Linux で既存の通話と画面共有が動く |
| P1 | パッチ 01 とラッパーのテスト | デコードせずにオブザーバーへ符号化済みフレームが届く |
| P2 | パッチ 02 とラッパーのテスト | 符号化済みフレームを流せて、キャプチャラーを通せる |
| P3 | パッチ 03 とラッパーのテスト | パススルーのループバックテストが、E2EE の有無にかかわらず通る |
| P4 | 01〜03 の上流への pull request | 提案が open になっている (PoC ではマージは不要) |

## 9. リスクと対策

| リスク | 対策 |
|---|---|
| 段階 A と段階 B でフラグ (`RTC_DCHECK_IS_ON`、libc++ の ABI 名前空間 `__Cr`、`_LIBCPP_HARDENING_MODE`、rtti/exceptions) が違い、構造体のレイアウトが崩れる | 記録したフラグをそのまま使う。シンボルを比べる。スモークテストをする |
| ラッパーのビデオアダプターが符号化済みフレームを縮小しようとして、nullptr に `ToI420()` を呼ぶ | パッチ 02 で符号化済みフレームはアダプターを通さない。`scaling_settings=kOff`。sardry は maintainResolution |
| レシーバーに付けられるトランスフォーマーは 1 つで、E2EE と取り合う | WHIP の接続では E2EE を使わない。有効にされたらエラーをログに残す |
| webrtc を上げたときにパッチ 03 がずれる (`VideoEncoder` のインターフェース) | 触る範囲が小さい。段階 A の計測とスモークテストで気づける |
| 段階 A が標準ランナーに収まらない | `/mnt` を使い、ディスクを空ける。テストと arm64 を外す。計測の後にコーデックを削る。必要なら同期とビルドを 2 つのジョブに分ける |
| Release アセットが 2 GB を超える | zstd の圧縮を強める。アーカイブを分割する |
| OBS が PLI を無視するので、あとから来た視聴者が待つ | 許容する。キーフレーム間隔 1〜2 秒を推奨する |
| ビットレートに追従できない | 次のキーフレームまでフレームを捨てる。控えめな CBR を推奨する |
| OBS の AV1 は線形チェーンに合わない参照を使う | 依存関係記述子は L1T1 として送る。SFU はフレームを 1 本のチェーンとして転送するが、ビットストリーム自体はデコードできる |
| Opus のパケットがキャリアに収まらない | キャリアは 10ms あたり 948 バイト。大きいパケットは捨てて `audioDropped` に数える。OBS のパケットはもっと小さい |
| コンフォートノイズ (CN) とパススルーを併用する | CNG はエンコーダーをまとめて呼び、まとまりの最後まで出力を許さない。LiveKit は CN をネゴシエートせず、OBS の既定の 20ms パケットはそのまとまりに収まる |

## 10. 未決事項

- 同期のステップで、上流の `scripts/build.py` を使い回すか、その処理を `stage_a.py` に写すか。
- パッチ 03 を上流に提案するときの形。メンテナンスする側が別の設計 (エンコーダーを通さない「符号化済みソース」など) を好む場合は、その設計に合わせてパッチを捨てる。
- コーデックの削減: 案 A (VP8、VP9、H.264、AV1 のデコードを残し、AV1 エンコーダーと H.265 を削る) か、案 B (AV1 のデコードも削る) か。A3 の後に決める。AV1 のパススルーを入れたので、デコードは視聴側に必要です。
