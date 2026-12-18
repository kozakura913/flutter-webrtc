# Patched libwebrtc for the encoded relay PoC

This directory holds the build recipe for the Linux libwebrtc used by the
encoded relay, as described in `docs/design/obs_whip/libwebrtc_patch_plan.md`.
It does not vendor libwebrtc: `VERSIONS` pins the upstream repositories, and
the two workflows apply the patches at build time.

- `VERSIONS`: pinned commits, GN arguments, and patch hashes.
- `patches/01-receiver-encoded-frames.patch`: exposes encoded video frames
  from an `RTCRtpReceiver` without decoding them.
- `patches/02-encoded-video-frame.patch`: adds `RTCVideoFrame::CreateEncoded`
  and keeps encoded frames out of the video adapter.
- `patches/03-passthrough-video-encoder.patch`: adds the switching H.264
  passthrough encoder and factory wrapper.
- `patches/core/add-webrtc-bundle-target.patch`: adds the `webrtc_bundle`
  complete static library used by stage A.
- `scripts/stage_a.py`: builds the bundle (slow, run manually).
- `scripts/stage_b.py`: builds and packages `libwebrtc.so` from a bundle. The
  link step needs the development packages for the system libraries the
  wrapper uses (GLib/GIO, X11, GBM, libdrm); the build workflow installs them.
- `scripts/verify.py`: compares exported symbols with the reference build.

The Linux release tag in `third_party/libwebrtc_version.ini` must match
`release_tag` in `VERSIONS`. `libwebrtc-build.yml` uses that Release as the
persistent store: it downloads the bundle when present, otherwise runs stage A
and uploads the result. The actions cache is only a speed-up. `release_tag` is
also the bundle cache key, so bump it when the WebRTC commit, the core GN patch,
the GN args, or the bundle layout change. The same job also uploads the final
`libwebrtc-linux-x64-release.zip` to the Release so the plugin's CMake can
download it. `libwebrtc-bundle.yml` remains a manual rebuild/publish fallback.
