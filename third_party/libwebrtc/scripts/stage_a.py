#!/usr/bin/env python3
"""Build the libwebrtc bundle used by the encoded relay PoC.

This is stage A from docs/design/obs_whip/libwebrtc_patch_plan.md. It checks
out the pinned webrtc-sdk/webrtc tree with the pinned webrtc-build scripts,
applies the wrapper patches and the bundle target patch, builds
``webrtc_bundle`` plus the libc++ archives, and packages the result as
``webrtc-bundle-linux-x64.tar.zst``.

The command is intentionally explicit: it uses the same sync and patch
mechanism as the upstream webrtc-build scripts instead of keeping a second
copy of those rules here.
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
from pathlib import Path

HERE = Path(__file__).resolve()
LIBWEBRTC_DIR = HERE.parents[1]
REPO_ROOT = HERE.parents[3]
VERSIONS_PATH = LIBWEBRTC_DIR / "VERSIONS"
CACHE_DIR = Path.home() / ".cache" / "sardry-webrtc"
BUNDLE_NAME = "webrtc-bundle-linux-x64"

WRAPPER_PATCHES = [
    "custom_audio_source_m150.patch",
    "add_libwebrtc_build_target.patch",
    "fix_desktop_capture_compile.patch",
]


def run(command: list[str], cwd: Path | None = None, env: dict | None = None):
    printable = " ".join(str(part) for part in command)
    print(f"+ {printable}", flush=True)
    subprocess.run(command, cwd=str(cwd) if cwd else None, env=env, check=True)


def clone_at(url: str, commit: str, dest: Path):
    if not (dest / ".git").is_dir():
        dest.parent.mkdir(parents=True, exist_ok=True)
        run(["git", "clone", "--quiet", url, str(dest)])
    # Pinned commits are not always reachable from the default branch (for
    # example a merge commit from a release PR), so fetch the SHA explicitly
    # instead of relying on the clone's branch history.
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


def apply_patches(wrapper_dir: Path, src_dir: Path, versions: dict):
    for patch in WRAPPER_PATCHES:
        path = wrapper_dir / "patches" / patch
        if path.is_file():
            run(["git", "apply", "--ignore-whitespace", str(path)], cwd=src_dir)
    core_patch = LIBWEBRTC_DIR / "patches" / "core" / "add-webrtc-bundle-target.patch"
    run(["git", "apply", "--ignore-whitespace", str(core_patch)], cwd=src_dir)


def copy_headers(src_dir: Path, out_dir: Path, bundle: Path):
    include_root = bundle / "include" / "webrtc"
    include_root.mkdir(parents=True, exist_ok=True)
    for path in src_dir.rglob("*.h"):
        relative = path.relative_to(src_dir)
        if relative.parts[0] in ("out", "third_party", ".git", "libwebrtc"):
            continue
        destination = include_root / relative
        destination.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(path, destination)

    generated = out_dir / "gen"
    if generated.is_dir():
        shutil.copytree(generated, bundle / "include" / "gen", dirs_exist_ok=True)

    third_party_sources = {
        "abseil-cpp": src_dir / "third_party" / "abseil-cpp",
        "libyuv": src_dir / "third_party" / "libyuv",
        "boringssl": src_dir / "third_party" / "boringssl" / "src" / "include",
        "libc++": src_dir / "third_party" / "libc++" / "src" / "include",
        "libjpeg_turbo": src_dir / "third_party" / "libjpeg_turbo",
    }
    for name, source in third_party_sources.items():
        if source.is_dir():
            shutil.copytree(source, bundle / "include" / "third_party" / name,
                            dirs_exist_ok=True)


def find_one(root: Path, name: str) -> Path | None:
    matches = sorted(root.rglob(name))
    return matches[0] if matches else None


def write_flags(src_dir: Path, out_dir: Path, bundle: Path):
    flags_dir = bundle / "flags"
    flags_dir.mkdir(parents=True, exist_ok=True)
    compile_commands = out_dir / "compile_commands.json"
    if not compile_commands.is_file():
        raise SystemExit(f"missing {compile_commands}; gn did not export compile commands")

    records = json.loads(compile_commands.read_text())
    record = next(
        (item for item in records
         if "/libwebrtc/src/" in item.get("file", "").replace("\\", "/")),
        None,
    )
    if record is None:
        raise SystemExit("no libwebrtc wrapper compile command in compile_commands.json")

    command = record.get("command")
    if command is None:
        import shlex
        command = " ".join(shlex.quote(part) for part in record["arguments"])

    compile_flags = {
        "source_root": str(src_dir / "libwebrtc"),
        "webrtc_src_root": str(src_dir),
        "out_dir": str(out_dir),
        "record": {
            "command": command,
            "directory": record.get("directory", str(out_dir)),
            "file": record["file"],
        },
    }
    (flags_dir / "compile.json").write_text(
        json.dumps(compile_flags, indent=2) + "\n")

    commands = subprocess.check_output(
        ["ninja", "-C", str(out_dir), "-t", "commands", "libwebrtc"],
        text=True)
    link_lines = [line for line in commands.splitlines()
                  if "libwebrtc.so" in line and " -o " in line]
    if not link_lines:
        raise SystemExit("could not find the libwebrtc link command")
    (flags_dir / "link.json").write_text(
        json.dumps({"command": link_lines[-1]}, indent=2) + "\n")


def package_bundle(src_dir: Path, out_dir: Path, output_dir: Path,
                   versions: dict) -> Path:
    if output_dir.exists():
        shutil.rmtree(output_dir)
    output_dir.mkdir(parents=True)

    (output_dir / "lib").mkdir()
    for name in ("libwebrtc_bundle.a", "libc++.a", "libc++abi.a"):
        path = find_one(out_dir, name)
        if path is None:
            raise SystemExit(f"missing build output {name}")
        shutil.copy2(path, output_dir / "lib" / name)

    reference = find_one(out_dir, "libwebrtc.so")
    if reference is None:
        raise SystemExit("missing reference libwebrtc.so")
    (output_dir / "reference").mkdir()
    shutil.copy2(reference, output_dir / "reference" / "libwebrtc.so")

    copy_headers(src_dir, out_dir, output_dir)
    write_flags(src_dir, out_dir, output_dir)

    shutil.copy2(VERSIONS_PATH, output_dir / "VERSIONS")
    licenses = output_dir / "LICENSES"
    licenses.mkdir()
    for item in (src_dir / "LICENSE", src_dir / "NOTICE",
                 LIBWEBRTC_DIR.parent / ".." / "LICENSE"):
        if item.is_file():
            shutil.copy2(item, licenses / item.name)

    asset = (output_dir.parent / versions["bundle"]["asset"]).resolve()
    run(["tar", "--zstd", "-cf", str(asset), "-C", str(output_dir.parent),
         output_dir.name])
    return asset


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--work-dir", default=str(CACHE_DIR / "stage-a"))
    parser.add_argument("--output-dir", default="")
    parser.add_argument("--keep-out", action="store_true")
    args = parser.parse_args()

    versions = json.loads(VERSIONS_PATH.read_text())
    repos = versions["repositories"]
    work = Path(args.work_dir).resolve()
    work.mkdir(parents=True, exist_ok=True)

    cache_build = CACHE_DIR / f"webrtc-build-{repos['webrtc_build']['commit'][:12]}"
    clone_at(repos["webrtc_build"]["url"], repos["webrtc_build"]["commit"],
             cache_build)
    wrapper = CACHE_DIR / f"wrapper-{repos['wrapper']['commit'][:12]}"
    clone_at(repos["wrapper"]["url"], repos["wrapper"]["commit"], wrapper)

    heartbeat()

    env = os.environ.copy()
    run([sys.executable, str(cache_build / "scripts" / "build.py"), "sync",
         "libwebrtc_linux_x64", "--work-dir", str(work),
         "--commit", repos["webrtc"]["commit"]], env=env)

    source_root = work / "_source" / "webrtc"
    src_dir = source_root / "src"
    depot_tools = work / "_source" / "depot_tools"
    env["PATH"] = f"{depot_tools}{os.pathsep}{env.get('PATH', '')}"
    os.environ["PATH"] = env["PATH"]

    run(["git", "checkout", "--quiet", "--force", repos["webrtc"]["commit"]],
        cwd=src_dir)
    run(["git", "clean", "-qdf"], cwd=src_dir)
    copy_wrapper(wrapper, src_dir)
    apply_patches(wrapper, src_dir, versions)

    out_dir = src_dir / "out" / "bundle-release"
    gn_args = " ".join(versions["gn_args"])
    run(["gn", "gen", str(out_dir), f"--args={gn_args}",
         "--export-compile-commands"], cwd=src_dir)
    run(["autoninja", "-C", str(out_dir), "webrtc_bundle", "libc++",
         "libc++abi", "libwebrtc"], cwd=src_dir)

    output = Path(args.output_dir).resolve() if args.output_dir else \
        work / "_package" / BUNDLE_NAME
    asset = package_bundle(src_dir, out_dir, output, versions)
    print(f"bundle: {asset}")
    print(f"sha256: {sha256(asset)}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
