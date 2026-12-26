# Patched libwebrtc for the encoded relay PoC

This directory holds the build recipe for the patched libwebrtc used by the
encoded relay (Linux x64 and Windows x64). It does not vendor libwebrtc:
`VERSIONS` pins the upstream repositories, and the workflows apply the patches
at build time.

- `VERSIONS`: pinned commits, GN arguments, and patch hashes.
- `patches/01-receiver-encoded-frames.patch`: exposes encoded video frames
  from an `RTCRtpReceiver` without decoding them. With no observer set it
  forwards frames to the receiver's decoder, because WebRTC's
  `SetFrameTransformer` does not accept nullptr.
  `SetEncodedVideoFrameDecodingEnabled(true)` additionally hands every video
  frame to the receiver's own decoder after the observer has seen it, so a
  relay-backed receiver can still render its media track (off by default,
  costs CPU per frame, and never changes what the observer receives).
- `patches/02-encoded-video-frame.patch`: adds `RTCVideoFrame::CreateEncoded`
  and keeps encoded frames out of the video adapter. A frame can carry a
  ref-counted `RTCKeyFrameRequestSink` so the encoder can ask the relay for a
  key frame; the sink is an interface because plugin and library use different
  standard libraries. The sender's RTP
  timestamp travels on the frame, and the custom video source derives a
  strictly increasing `ntp_time_ms` from it so frames arriving in the same
  millisecond are not dropped by `VideoStreamEncoder`.
- `patches/03-passthrough-video-encoder.patch`: adds the switching H.264 and
  AV1 passthrough encoder and factory wrapper. AV1 is limited to L1T1 and needs
  the frame dependency structure the patch attaches to key frames. The factory
  adds the passthrough formats to both `GetSupportedFormats()` and
  `GetImplementations()`: the SDP offer reads the former, while the sender
  picks its codec from the latter in `SelectSendVideoCodecs()`. The added
  AV1 format advertises L1T1 in its `scalability_modes`, because
  `CheckScalabilityModeValues()` validates every `SetParameters()` carrying a
  mode against the negotiated codec and refuses modes that are not advertised.
  Delta frames are held until a key frame only when the input timeline proves
  a hole: a gap in the sender's `source_sequence` (assigned by the custom video
  source), an NTP jump over 500 ms, or a failed `OnEncodedImage` call. A
  `frame_types` KEY request (viewer PLI/FIR or `setParameters`) is only logged
  and never arms the wait: the WHIP receiver may ignore such requests, and
  freezing on every one keeps a self-sustaining stall cascade going. When the
  wait starts, the encoder asks the sender for a key frame once through the
  ref-counted sink that the frame carries (see patch 02's
  `RTCKeyFrameRequestSink`). The dependency descriptor structure now also
  carries the encoder's `resolutions`, the way `LibaomAv1Encoder` reports them,
  so an SFU can resolve the layer size of the relayed stream.
- `patches/04-passthrough-audio-encoder.patch`: adds the Opus passthrough
  encoder and factory wrapper. Relayed Opus packets travel through the local
  audio source as PCM carriers (see `include/rtc_passthrough_audio.h`), so they
  are never decoded and re-encoded.
- `patches/05-desktop-thumbnail-thread-safety.patch`: makes
  `MediaSourceImpl::thumbnail_` safe against concurrent access. The X11
  thumbnail worker, the capturer's `worker_thread_` and the signaling thread
  touched it without a lock while the screen-share picker requested
  thumbnails, corrupting the heap (a use-after-free). `thumbnail_` now sits
  behind a `webrtc::Mutex`, and `SaveCaptureResult()` rejects null frames,
  non-positive sizes and short strides, recreates the I420 buffer per
  dimension instead of by pixel count, and converts with `libyuv::ARGBToI420`
  on non Windows builds, where the Windows-only `libyuv::ConvertToI420` path
  read outside the frame.
- `patches/core/add-webrtc-bundle-target.patch`: adds the `webrtc_bundle`
  complete static library used by stage A.
- `scripts/stage_a.py`: builds the bundle (slow, run manually).
- `scripts/stage_b.py`: builds and packages `libwebrtc.so` from a bundle. It
  links against the sysroot libraries shipped in the bundle, so the result
  keeps stage A's glibc baseline instead of the build host's.
- `scripts/stage_windows.py`: builds and packages the Windows x64 DLL with
  GN/Ninja from the pinned webrtc-build scripts. It applies patches 01-05 to
  the libwebrtc-wrapper checkout, copies it into the WebRTC tree with the
  upstream Windows wrapper patches listed in `VERSIONS`, and uses the
  `windows.gn_args` entries there (including `use_rtti=true`, which the
  patches' `dynamic_cast` needs and Chromium disables by default). The result
  has the upstream `libwebrtc-win-x64-release.zip` layout
  (`lib/libwebrtc.dll`, `lib/libwebrtc.dll.lib`, `include/`, `LICENSE`).
- `scripts/verify.py`: compares exported symbols with the reference build.
- `scripts/relay_detach_test.py`: builds and runs the native tests in `tests/`
  against a bundle; each test file documents what it checks in its header.
  `tests/relay_detach_contract_test.cc` also builds against the pre-fix patch,
  where it fails.

The Linux release tag in `third_party/libwebrtc_version.ini` must match
`artifact_tag` in `VERSIONS` (it falls back to `release_tag` when absent), and
so must the Windows override. `libwebrtc-build.yml` uses the `release_tag`
Release as the persistent store for the stage A bundle: it downloads the
bundle when present, otherwise runs stage A and uploads the result. The
actions cache is only a speed-up. `release_tag` is also the bundle cache key,
so bump it when the WebRTC commit, the core GN patch, the GN args, or the
bundle layout change. The same workflow uploads the final
`libwebrtc-linux-x64-release.zip` and, from the `windows` job on
`windows-2022`, `libwebrtc-win-x64-release.zip` to the `artifact_tag` Release
so the plugin's CMake can download them; this lets a wrapper-patch-only change
ship without rebuilding the stage A bundle. The manifest's `_linux` and
`_windows` releases are selected for the respective x64 desktop targets only;
Linux arm64, flutter-elinux, and Windows arm64 keep the common upstream build
with the relay compiled as a stub. `libwebrtc-bundle.yml` remains a manual
rebuild/publish fallback.

After the Windows job has uploaded a new archive, pin its SHA-256 in
`third_party/libwebrtc_version.ini` as `sha256_windows` together with the
artifact tag (the Windows build runs in CI, so the hash is recorded from that
publish).
