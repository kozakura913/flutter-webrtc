# Patched libwebrtc for the encoded relay PoC

This directory holds the build recipe for the Linux libwebrtc used by the
encoded relay. It does not vendor libwebrtc: `VERSIONS` pins the upstream repositories, and
the two workflows apply the patches at build time.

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
  Delta frames are held until a key frame after a key frame request, a large
  timestamp gap, or a failed `OnEncodedImage` call; when the wait starts, the
  encoder asks the sender for a key frame through the ref-counted sink that
  the frame carries (see patch 02's `RTCKeyFrameRequestSink`).
- `patches/04-passthrough-audio-encoder.patch`: adds the Opus passthrough
  encoder and factory wrapper. Relayed Opus packets travel through the local
  audio source as PCM carriers (see `include/rtc_passthrough_audio.h`), so they
  are never decoded and re-encoded.
- `patches/core/add-webrtc-bundle-target.patch`: adds the `webrtc_bundle`
  complete static library used by stage A.
- `scripts/stage_a.py`: builds the bundle (slow, run manually).
- `scripts/stage_b.py`: builds and packages `libwebrtc.so` from a bundle. It
  links against the sysroot libraries shipped in the bundle, so the result
  keeps stage A's glibc baseline instead of the build host's.
- `scripts/verify.py`: compares exported symbols with the reference build.
- `scripts/relay_detach_test.py`: builds and runs the native tests in `tests/`
  against a bundle. They check how the receiver wrapper detaches the encoded
  frame observer: it must never pass nullptr to `SetFrameTransformer`, and with
  no observer set every frame has to come back through the callback the
  receiver registered. `tests/relay_detach_contract_test.cc` also builds
  against the pre-fix patch, where it fails.
  `tests/av1_scalability_mode_test.cc` checks the AV1 scalability contract:
  the format advertises L1T1, `QueryCodecSupport()` accepts L1T1 and refuses
  L1T2/L1T3, and `CheckScalabilityModeValues()` accepts what the encoder can
  forward. `tests/relay_preview_test.cc` checks the preview decoding switch:
  the observer and the decoder callback each see every frame exactly once
  when it is on and only the observer when it is off, and the audio and
  detach paths stay untouched.

The Linux release tag in `third_party/libwebrtc_version.ini` must match
`artifact_tag` in `VERSIONS` (it falls back to `release_tag` when absent).
`libwebrtc-build.yml` uses the `release_tag` Release as the persistent store for
the stage A bundle: it downloads the bundle when present, otherwise runs stage A
and uploads the result. The actions cache is only a speed-up. `release_tag` is
also the bundle cache key, so bump it when the WebRTC commit, the core GN patch,
the GN args, or the bundle layout change. The same job uploads the final
`libwebrtc-linux-x64-release.zip` to the `artifact_tag` Release so the plugin's
CMake can download it, which lets a stage B only change (the wrapper patches)
ship without rebuilding the bundle. `libwebrtc-bundle.yml` remains a manual
rebuild/publish fallback.
