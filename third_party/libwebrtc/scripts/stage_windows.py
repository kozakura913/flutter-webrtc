#!/usr/bin/env python3
"""Build the patched libwebrtc DLL used by the encoded relay on Windows x64.

Unlike Linux stage A/B, Windows builds the wrapper and WebRTC together with
Chromium's GN/Ninja toolchain, so there is only one stage. This script syncs
the pinned webrtc-sdk/webrtc checkout with the pinned webrtc-build scripts,
applies the fork's wrapper patches (01-05) to the pinned libwebrtc-wrapper
checkout, copies it into the WebRTC tree with the upstream Windows wrapper
patches, builds ``libwebrtc`` and packages the upstream
``libwebrtc-win-x64-release.zip`` layout:

  libwebrtc-x64-release/lib/libwebrtc.dll
  libwebrtc-x64-release/lib/libwebrtc.dll.lib
  libwebrtc-x64-release/include/...
  libwebrtc-x64-release/LICENSE

The Windows GN arguments live in ``VERSIONS`` under ``windows.gn_args``. They
include ``use_rtti=true`` because the fork's patches use dynamic_cast, while
Chromium's default Windows configuration disables RTTI.

The command runs on Windows (GitHub's windows-2022 runner or a local Windows
machine with Visual Studio 2022). --no-history is recommended on throwaway CI
runners to keep the gclient sync small.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import shutil
import subprocess
import sys
import threading
import time
import zipfile
from pathlib import Path

HERE = Path(__file__).resolve()
LIBWEBRTC_DIR = HERE.parents[1]
VERSIONS_PATH = LIBWEBRTC_DIR / "VERSIONS"
CACHE_DIR = Path.home() / ".cache" / "sardry-webrtc"
PATCHES = [
    "01-receiver-encoded-frames.patch",
    "02-encoded-video-frame.patch",
    "03-passthrough-video-encoder.patch",
    "04-passthrough-audio-encoder.patch",
    "05-desktop-thumbnail-thread-safety.patch",
]
ASSET_NAME = "libwebrtc-win-x64-release.zip"
STAGE_NAME = "libwebrtc-x64-release"


def run(command: list[str], cwd: Path | None = None,
        env: dict[str, str] | None = None):
    # Resolve through PATH/PATHEXT like webrtc-build does; on Windows gn and
    # autoninja are .bat wrappers, which CreateProcess does not find by name.
    executable = shutil.which(command[0]) or command[0]
    printable = " ".join(str(part) for part in command)
    print(f"+ {printable}", flush=True)
    subprocess.run([executable, *command[1:]],
                   cwd=str(cwd) if cwd else None, env=env, check=True)


def clone_at(url: str, commit: str, dest: Path):
    if not (dest / ".git").is_dir():
        dest.parent.mkdir(parents=True, exist_ok=True)
        run(["git", "-c", "core.autocrlf=false", "clone", "--quiet", url,
             str(dest)])
    if os.name == "nt":
        # Keep the worktree LF so the patches apply without CRLF noise, even
        # when reusing an existing checkout.
        run(["git", "config", "core.autocrlf", "false"], cwd=dest)
    # Pinned commits are not always reachable from the default branch, so the
    # SHA is fetched explicitly instead of relying on the clone's history.
    run(["git", "fetch", "--quiet", "origin", commit], cwd=dest)
    run(["git", "checkout", "--quiet", "--force", commit], cwd=dest)
    run(["git", "clean", "-qdf"], cwd=dest)


def sha256(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def heartbeat(interval: int = 120):
    def loop():
        while True:
            time.sleep(interval)
            print(f"[heartbeat] {time.strftime('%Y-%m-%dT%H:%M:%SZ', time.gmtime())}",
                  flush=True)

    thread = threading.Thread(target=loop, daemon=True)
    thread.start()


def apply_patch(path: Path, cwd: Path):
    if not path.is_file():
        raise SystemExit(f"missing patch: {path}")
    run(["git", "apply", "--ignore-space-change", "--ignore-whitespace",
         "--whitespace=nowarn", str(path)], cwd=cwd)


def copy_wrapper(wrapper_dir: Path, src_dir: Path):
    target = src_dir / "libwebrtc"
    if target.exists():
        shutil.rmtree(target)
    target.mkdir(parents=True)
    for item in ("include", "src", "test", "patches", "BUILD.gn", "LICENSE"):
        source = wrapper_dir / item
        if source.is_dir():
            shutil.copytree(source, target / item)
        elif source.is_file():
            shutil.copy2(source, target / item)


def verify_package(archive: Path):
    expected = {
        f"{STAGE_NAME}/lib/libwebrtc.dll",
        f"{STAGE_NAME}/lib/libwebrtc.dll.lib",
        f"{STAGE_NAME}/include/rtc_video_frame.h",
        f"{STAGE_NAME}/include/rtc_rtp_receiver.h",
        f"{STAGE_NAME}/include/rtc_passthrough_audio.h",
        f"{STAGE_NAME}/LICENSE",
    }
    with zipfile.ZipFile(archive) as zf:
        names = set(zf.namelist())
        missing = sorted(expected - names)
        if missing:
            raise SystemExit("archive is missing entries: " + ", ".join(missing))
        video_frame_header = zf.read(
            f"{STAGE_NAME}/include/rtc_video_frame.h").decode("utf-8")
        if "CreateEncoded" not in video_frame_header:
            raise SystemExit("rtc_video_frame.h does not declare CreateEncoded")
        receiver_header = zf.read(
            f"{STAGE_NAME}/include/rtc_rtp_receiver.h").decode("utf-8")
        if "SetEncodedVideoFrameObserver" not in receiver_header:
            raise SystemExit(
                "rtc_rtp_receiver.h does not declare "
                "SetEncodedVideoFrameObserver")
        import_lib = zf.read(f"{STAGE_NAME}/lib/libwebrtc.dll.lib")
        if b"?CreateEncoded@RTCVideoFrame@libwebrtc@@" not in import_lib:
            raise SystemExit(
                "libwebrtc.dll.lib does not import "
                "RTCVideoFrame::CreateEncoded (missing LIB_WEBRTC_API?)")


def package(wrapper: Path, out_dir: Path, artifact: Path):
    stage = artifact.parent / STAGE_NAME
    if stage.exists():
        shutil.rmtree(stage)
    (stage / "lib").mkdir(parents=True)
    for name in ("libwebrtc.dll", "libwebrtc.dll.lib"):
        source = out_dir / name
        if not source.is_file():
            raise SystemExit(f"missing build output: {source}")
        shutil.copy2(source, stage / "lib" / name)

    include_source = wrapper / "include"
    include_dest = stage / "include"
    for path in include_source.rglob("*"):
        if path.is_file() and not path.name.startswith("."):
            relative = path.relative_to(include_source)
            destination = include_dest / relative
            destination.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(path, destination)

    for name in ("LICENSE", "NOTICE"):
        source = wrapper / name
        if source.is_file():
            shutil.copy2(source, stage / name)

    if artifact.exists():
        artifact.unlink()
    artifact.parent.mkdir(parents=True, exist_ok=True)
    with zipfile.ZipFile(artifact, "w", zipfile.ZIP_DEFLATED) as zf:
        for root, _, files in os.walk(stage):
            for name in files:
                full = os.path.join(root, name)
                arcname = os.path.relpath(full, stage.parent).replace(
                    os.sep, "/")
                zf.write(full, arcname)

    digest = sha256(artifact)
    shasum = artifact.with_suffix(artifact.suffix + ".shasum")
    shasum.write_text(f"{digest}  {artifact.name}\n", newline="\n")
    return artifact


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--work-dir", default=str(CACHE_DIR / "stage-win"))
    parser.add_argument("--output", default="")
    parser.add_argument("--no-history", action="store_true",
                        help="shallow dependency checkout (smaller CI sync)")
    parser.add_argument("--no-verify", action="store_true")
    args = parser.parse_args()

    versions = json.loads(VERSIONS_PATH.read_text())
    repos = versions["repositories"]
    windows = versions["windows"]
    work = Path(args.work_dir).resolve()
    work.mkdir(parents=True, exist_ok=True)

    if os.name == "nt":
        run(["git", "config", "--global", "core.longpaths", "true"])

    build_repo = work / "_tools" / \
        f"webrtc-build-{repos['webrtc_build']['commit'][:12]}"
    clone_at(repos["webrtc_build"]["url"], repos["webrtc_build"]["commit"],
             build_repo)

    env = os.environ.copy()
    if os.name == "nt":
        env["DEPOT_TOOLS_WIN_TOOLCHAIN"] = "0"
        env["GYP_MSVS_VERSION"] = "2022"
        env["PYTHONIOENCODING"] = "utf-8"
    env["PYTHONUNBUFFERED"] = "1"

    heartbeat()

    sync_command = [
        sys.executable, str(build_repo / "scripts" / "build.py"), "sync",
        "libwebrtc_win_x64",
        "--work-dir", str(work),
        "--commit", repos["webrtc"]["commit"],
    ]
    if args.no_history:
        sync_command.append("--no-history")
    run(sync_command, env=env)

    wrapper = work / "wrapper"
    clone_at(repos["wrapper"]["url"], repos["wrapper"]["commit"], wrapper)
    for patch in PATCHES:
        apply_patch(LIBWEBRTC_DIR / "patches" / patch, wrapper)

    src_dir = work / "_source" / "webrtc" / "src"
    depot_tools = work / "_source" / "depot_tools"
    path_with_tools = f"{depot_tools}{os.pathsep}{os.environ.get('PATH', '')}"
    # On Windows CreateProcess resolves a bare command name (gn, autoninja)
    # through the parent's PATH, not the env mapping passed to Popen.
    os.environ["PATH"] = path_with_tools
    env["PATH"] = path_with_tools

    # Undo patches a previous run may have applied to tracked WebRTC files.
    # Do not git clean here: gclient's dependency checkouts live under src.
    run(["git", "reset", "--hard", "--quiet", repos["webrtc"]["commit"]],
        cwd=src_dir)
    copy_wrapper(wrapper, src_dir)
    for patch in windows["wrapper_patches"]:
        apply_patch(wrapper / "patches" / patch, src_dir)

    out_dir = src_dir / "out" / "libwebrtc-win-x64-release"
    gn_args = " ".join(windows["gn_args"])
    run(["gn", "gen", str(out_dir), f"--args={gn_args}"], cwd=src_dir, env=env)
    run(["autoninja", "-C", str(out_dir), "libwebrtc"], cwd=src_dir, env=env)

    artifact = Path(args.output).resolve() if args.output else \
        work / "_package" / ASSET_NAME
    package(wrapper, out_dir, artifact)
    if not args.no_verify:
        verify_package(artifact)
    print(f"asset: {artifact}")
    print(f"sha256: {sha256(artifact)}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
