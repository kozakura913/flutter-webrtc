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
import shlex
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

    # Keep the source-tree-relative layout so the recorded compile flags (for
    # example ../../third_party/libc++/src/include) map straight into the
    # bundle.
    third_party_sources = {
        "third_party/abseil-cpp": src_dir / "third_party" / "abseil-cpp",
        "third_party/boringssl/src/include":
            src_dir / "third_party" / "boringssl" / "src" / "include",
        "third_party/libc++/src/include":
            src_dir / "third_party" / "libc++" / "src" / "include",
        "third_party/libc++abi/src/include":
            src_dir / "third_party" / "libc++abi" / "src" / "include",
        "third_party/libjpeg_turbo":
            src_dir / "third_party" / "libjpeg_turbo",
        "third_party/libyuv": src_dir / "third_party" / "libyuv",
    }
    for name, source in third_party_sources.items():
        if source.is_dir():
            shutil.copytree(source, bundle / "include" / name,
                            dirs_exist_ok=True)

    # The recorded flags link with --sysroot, so ship its libraries and crt
    # objects too. Stage B then links against the same glibc and X11/GLib as
    # stage A instead of the build host's newer symbol versions.
    for sysroot in (src_dir / "build" / "linux").glob("*-sysroot"):
        if not sysroot.is_dir():
            continue
        relative = sysroot.relative_to(src_dir)
        for name in ("lib", "lib64", "usr/lib", "usr/lib64"):
            source = sysroot / name
            if source.is_dir():
                shutil.copytree(
                    source, bundle / "include" / "webrtc" / relative / name,
                    dirs_exist_ok=True, symlinks=True)

    # Chromium's generated libc++ headers (__config_site, __assertion_handler)
    # live in buildtools/third_party/libc++, not in the libc++ source include
    # directory. libc++ headers include them, so ship them alongside the copy.
    generated_libcxx = src_dir / "buildtools" / "third_party" / "libc++"
    libcxx_generated_dest = bundle / "include" / "buildtools" / \
        "third_party" / "libc++"
    if generated_libcxx.is_dir():
        shutil.copytree(generated_libcxx, libcxx_generated_dest,
                        dirs_exist_ok=True)

    # libc++ needs the generated ABI configuration. Chromium keeps it in
    # buildtools/third_party/libc++ and it is already copied above. Fall back
    # to a generated copy in the build tree, then to the Chromium ABI defaults
    # used by the prebuilt archive. Do not search the whole source tree: for
    # example BoringSSL ships its own __config_site for its libc++ tests.
    config_dest = libcxx_generated_dest / "__config_site"
    config_dest.parent.mkdir(parents=True, exist_ok=True)
    if not config_dest.is_file():
        config_site = next(
            (path for path in (out_dir / "gen").rglob("__config_site")
             if path.is_file()), None)
        if config_site is not None:
            shutil.copy2(config_site, config_dest)
        else:
            config_dest.write_text("""#ifndef _LIBCPP___CONFIG_SITE
#define _LIBCPP___CONFIG_SITE

#define _LIBCPP_ABI_NAMESPACE __Cr
#define _LIBCPP_ABI_VERSION 2
#define _LIBCPP_ABI_FORCE_ITANIUM 1
#define _LIBCPP_ABI_FORCE_MICROSOFT 0
#define _LIBCPP_HAS_THREADS 1
#define _LIBCPP_HAS_MONOTONIC_CLOCK 1
#define _LIBCPP_HAS_MUSL_LIBC 0
#define _LIBCPP_HAS_THREAD_API_PTHREAD 1
#define _LIBCPP_HAS_THREAD_API_EXTERNAL 0
#define _LIBCPP_HAS_THREAD_API_WIN32 0
#define _LIBCPP_HAS_THREAD_API_C11 0
#define _LIBCPP_HAS_VENDOR_AVAILABILITY_ANNOTATIONS 0
#define _LIBCPP_HAS_FILESYSTEM 1
#define _LIBCPP_HAS_RANDOM_DEVICE 1
#define _LIBCPP_HAS_LOCALIZATION 1
#define _LIBCPP_HAS_UNICODE 1
#define _LIBCPP_HAS_WIDE_CHARACTERS 1
#define _LIBCPP_HAS_TIME_ZONE_DATABASE 1
#define _LIBCPP_INSTRUMENTED_WITH_ASAN 0
#define _LIBCPP_HARDENING_MODE_DEFAULT _LIBCPP_HARDENING_MODE_EXTENSIVE

#endif
""")


def find_largest(root: Path, name: str) -> Path | None:
    matches = [path for path in root.rglob(name) if path.is_file()]
    return max(matches, key=lambda path: path.stat().st_size) if matches else None


def _resolve_archive_member(member: str, archive: Path, out_dir: Path) -> str:
    path = Path(member)
    if path.is_absolute():
        return str(path)
    for base in (archive.parent, out_dir):
        candidate = base / path
        if candidate.is_file():
            return str(candidate)
    return member


def make_fat_archive(source: Path, destination: Path, out_dir: Path):
    """Copy an archive, expanding a thin archive into a normal one."""
    with source.open("rb") as stream:
        magic = stream.read(8)
    if magic != b"!<thin>\n":
        shutil.copy2(source, destination)
    else:
        members = subprocess.check_output(
            ["ar", "t", str(source)], text=True).splitlines()
        if not members:
            raise SystemExit(f"thin archive has no members: {source}")
        resolved = [_resolve_archive_member(member, source, out_dir)
                    for member in members]
        subprocess.run(["ar", "crs", str(destination), *resolved], check=True)

    members = subprocess.check_output(
        ["ar", "t", str(destination)], text=True).splitlines()
    if not members:
        raise SystemExit(f"archive is empty: {source}")


def expand_link_command(line: str, out_dir: Path) -> list[str]:
    """Return the clang command with its response files expanded.

    The build wraps the real link command in gcc_solink_wrapper.py and passes
    the object list through a response file. Stage B rebuilds the link with the
    replacement wrapper objects, so the recorded command must be the compiler
    invocation itself with the response file contents inlined.
    """
    tokens = shlex.split(line)
    if "--" not in tokens:
        raise SystemExit("link command has no compiler after --")
    tokens = tokens[tokens.index("--") + 1:]
    expanded = []
    for token in tokens:
        if token.startswith("@"):
            response = Path(token[1:])
            if not response.is_absolute():
                response = out_dir / response
            if not response.is_file():
                raise SystemExit(f"missing link response file: {response}")
            expanded.extend(shlex.split(response.read_text()))
        else:
            expanded.append(token)
    if not expanded:
        raise SystemExit("link command expanded to nothing")
    return expanded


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

    # Record the exact source list GN built (including sources behind
    # platform conditionals such as libwebrtc_desktop_capture) so stage B does
    # not have to re-evaluate BUILD.gn.
    wrapper_root = (src_dir / "libwebrtc").resolve()
    wrapper_sources = set()
    for item in records:
        path = os.path.normpath(os.path.join(
            item.get("directory", str(out_dir)), item["file"]))
        try:
            relative = Path(path).resolve().relative_to(wrapper_root)
        except ValueError:
            continue
        if relative.parts and relative.parts[0] == "src" and \
                relative.suffix in (".cc", ".cpp", ".c"):
            wrapper_sources.add(str(relative))
    if not wrapper_sources:
        raise SystemExit("no libwebrtc wrapper sources in compile_commands.json")

    command = record.get("command")
    if command is None:
        command = " ".join(shlex.quote(part) for part in record["arguments"])

    compile_flags = {
        "source_root": str(src_dir / "libwebrtc"),
        "webrtc_src_root": str(src_dir),
        "out_dir": str(out_dir),
        "sources": sorted(wrapper_sources),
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

    tokens = expand_link_command(link_lines[-1], out_dir)
    (flags_dir / "link.json").write_text(
        json.dumps({"command": shlex.join(tokens)}, indent=2) + "\n")


def package_bundle(src_dir: Path, out_dir: Path, output_dir: Path,
                   versions: dict) -> Path:
    if output_dir.exists():
        shutil.rmtree(output_dir)
    output_dir.mkdir(parents=True)

    (output_dir / "lib").mkdir()
    for name in ("libwebrtc_bundle.a", "libc++.a", "libc++abi.a"):
        path = find_largest(out_dir, name)
        if path is None:
            raise SystemExit(f"missing build output {name}")
        make_fat_archive(path, output_dir / "lib" / name, out_dir)

    reference = find_largest(out_dir, "libwebrtc.so")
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
    # Keep Ninja's @response files after the build. Ninja and Siso delete them
    # once the link command succeeds, but stage B needs the recorded link
    # command with the response file expanded.
    run(["ninja", "-d", "keeprsp", "-C", str(out_dir), "webrtc_bundle",
         "libc++", "libc++abi", "libwebrtc"], cwd=src_dir)

    output = Path(args.output_dir).resolve() if args.output_dir else \
        work / "_package" / BUNDLE_NAME
    asset = package_bundle(src_dir, out_dir, output, versions)
    print(f"bundle: {asset}")
    print(f"sha256: {sha256(asset)}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
