#!/usr/bin/env python3
"""Build the patched libwebrtc shared library from a stage A bundle.

This is stage B from docs/design/obs_whip/libwebrtc_patch_plan.md. It downloads
(or reuses) the bundle produced by ``stage_a.py``, applies patches 01-04 to the
pinned libwebrtc-wrapper checkout, compiles the wrapper sources with the
recorded flags, links ``libwebrtc.so``, and writes the same
``libwebrtc-linux-x64-release.zip`` layout that third_party/CMakeLists.txt
expects.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import shlex
import shutil
import subprocess
import sys
import tarfile
import urllib.request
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
]


def run(command: list[str], cwd: Path | None = None):
    print("+ " + " ".join(str(part) for part in command), flush=True)
    subprocess.run(command, cwd=str(cwd) if cwd else None, check=True)


UNKNOWN_OPTION = re.compile(
    r"(?:unknown argument|unknown warning option|unsupported option)"
    r"[: ]+\s*'([^']+)'")


def run_with_unknown_option_retry(command: list[str], cwd: Path | None = None):
    """Run a clang command, dropping options this clang does not know.

    Stage A records the full Chromium clang command line. Stage B may use a
    different clang (for example the Ubuntu package), so options introduced in
    a newer LLVM revision have to be removed instead of failing the build.
    """
    current = list(command)
    for _ in range(64):
        result = subprocess.run(
            current, cwd=str(cwd) if cwd else None, text=True,
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        if result.returncode == 0:
            return
        match = UNKNOWN_OPTION.search(result.stdout)
        if not match:
            print(result.stdout, flush=True)
            raise subprocess.CalledProcessError(
                result.returncode, current, output=result.stdout)
        unsupported = match.group(1)
        filtered = []
        for argument in current:
            if argument == unsupported:
                # -mllvm and -Xclang take the option as the next argument.
                if filtered and filtered[-1] in ("-mllvm", "-Xclang"):
                    filtered.pop()
                continue
            filtered.append(argument)
        if filtered == current:
            print(result.stdout, flush=True)
            raise subprocess.CalledProcessError(
                result.returncode, current, output=result.stdout)
        print(f"stage B: dropping unsupported clang option {unsupported}",
              flush=True)
        current = filtered
    raise RuntimeError("too many unsupported clang options")


def sha256(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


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


def fetch_bundle(versions: dict, explicit: str = "") -> Path:
    if explicit:
        path = Path(explicit).resolve()
        if not path.is_file():
            raise SystemExit(f"bundle not found: {path}")
        return path

    bundle = versions["bundle"]
    CACHE_DIR.mkdir(parents=True, exist_ok=True)
    path = CACHE_DIR / bundle["asset"]
    expected = bundle.get("sha256", "")
    if path.is_file() and (not expected or sha256(path) == expected):
        return path
    if not bundle.get("url"):
        raise SystemExit("VERSIONS does not define bundle.url")
    print(f"downloading {bundle['url']}", flush=True)
    temporary = path.with_suffix(path.suffix + ".part")
    urllib.request.urlretrieve(bundle["url"], temporary)
    if expected and sha256(temporary) != expected:
        temporary.unlink(missing_ok=True)
        raise SystemExit("downloaded bundle does not match VERSIONS bundle.sha256")
    temporary.replace(path)
    return path


def extract_bundle(path: Path, versions: dict) -> Path:
    target = CACHE_DIR / f"bundle-{versions['release_tag']}"
    if target.is_dir():
        return target
    target.mkdir(parents=True)
    run(["tar", "--zstd", "-xf", str(path), "-C", str(target)])
    children = [child for child in target.iterdir() if child.is_dir()]
    if len(children) == 1:
        return children[0]
    return target


def rewrite_path(value: str, old_wrapper: str, new_wrapper: Path,
                 old_src: str, old_out: str, bundle: Path) -> str:
    if old_wrapper and value.startswith(old_wrapper):
        return str(new_wrapper) + value[len(old_wrapper):]
    if old_out and not os.path.isabs(value):
        candidate = os.path.normpath(os.path.join(old_out, value))
        if candidate != value:
            rewritten = rewrite_path(candidate, old_wrapper, new_wrapper,
                                     old_src, old_out, bundle)
            if rewritten != candidate:
                return rewritten
        return value

    # Chromium's generated libc++ headers (__assertion_handler and
    # __config_site) are in buildtools/third_party/libc++, not in the libc++
    # source include directory. Check this before the generic third_party
    # mapping below, which would otherwise point at the libc++ sources.
    buildtools_marker = "/buildtools/third_party/"
    if buildtools_marker in value:
        index = value.rfind(buildtools_marker)
        suffix = value[index + len(buildtools_marker):]
        return str(bundle / "include" / "buildtools" / "third_party" / suffix)

    marker = "/third_party/"
    if marker in value:
        index = value.rfind(marker)
        suffix = value[index + len(marker):]
        first = suffix.split("/", 1)[0]
        if first in ("abseil-cpp", "libyuv", "boringssl", "libc++",
                     "libc++abi", "libjpeg_turbo"):
            return str(bundle / "include" / "third_party" / first) + \
                ("/" + suffix.split("/", 1)[1] if "/" in suffix else "")
    if old_out and value.startswith(old_out):
        suffix = value[len(old_out):].lstrip("/")
        if suffix == "gen":
            return str(bundle / "include" / "gen")
        if suffix.startswith("gen/"):
            return str(bundle / "include" / "gen" / suffix[len("gen/"):])
        return str(bundle / "include" / "gen" / suffix)
    if old_src and value.startswith(old_src):
        return str(bundle / "include" / "webrtc") + value[len(old_src):]
    return value


def rewrite_arguments(arguments: list[str], old_wrapper: str,
                      new_wrapper: Path, old_src: str, old_out: str,
                      bundle: Path) -> list[str]:
    result = []
    for argument in arguments:
        prefix = ""
        value = argument
        for candidate in ("-I", "-isystem", "-iquote", "-include",
                          "--sysroot="):
            if value.startswith(candidate) and len(value) > len(candidate):
                prefix = candidate
                value = value[len(candidate):]
                break
        if prefix or value.startswith("/") or value.startswith("../") or \
                value.startswith("..\\"):
            value = rewrite_path(value, old_wrapper, new_wrapper, old_src,
                                 old_out, bundle)
        result.append(prefix + value)
    return result


def wrapper_sources(wrapper: Path, flags: dict) -> list[Path]:
    recorded = flags.get("sources")
    if recorded:
        names = list(recorded)
        # Patches may add sources that GN did not know about in stage A.
        for patch in PATCHES:
            text = (LIBWEBRTC_DIR / "patches" / patch).read_text()
            for match in re.finditer(
                    r"^\+\+\+ b/(.+\.(?:cc|cpp|c))\s*$", text, re.M):
                name = match.group(1)
                if name not in names and (wrapper / name).is_file():
                    names.append(name)
        return [wrapper / name for name in names if (wrapper / name).is_file()]

    build_gn = (wrapper / "BUILD.gn").read_text()
    match = re.search(r"sources = \[(.*?)\]", build_gn, re.S)
    if not match:
        raise SystemExit("could not find sources in libwebrtc-wrapper BUILD.gn")
    names = re.findall(r'"([^"]+\.cc)"', match.group(1))
    return [wrapper / name for name in names if (wrapper / name).is_file()]


def compile_arguments(wrapper: Path, bundle: Path, flags: dict) -> list[str]:
    """Return the recorded clang arguments, ready to compile one source."""
    record = flags["record"]
    command = record["command"]
    arguments = shlex.split(command)
    arguments[0] = os.environ.get("CXX", "clang++")
    arguments = rewrite_arguments(arguments, flags["source_root"], wrapper,
                                  flags["webrtc_src_root"], flags["out_dir"],
                                  bundle)
    # The recorded -I../.. pointed at the WebRTC source root, where includes
    # such as "third_party/libyuv/include/libyuv.h" resolved. The bundle packs
    # those directories under include/, so expose that directory as a root.
    arguments.append(f"-I{bundle / 'include'}")

    try:
        source_index = arguments.index("-c") + 1
        arguments.pop(source_index)
        arguments.pop(source_index - 1)
    except ValueError:
        pass
    try:
        output_index = arguments.index("-o")
        arguments.pop(output_index + 1)
        arguments.pop(output_index)
    except ValueError:
        pass
    # A single dependency file would be overwritten by every source.
    for option in ("-MF", "-MT", "-MQ"):
        while option in arguments:
            index = arguments.index(option)
            arguments.pop(index + 1)
            arguments.pop(index)
    return arguments


def prune_unknown_options(arguments: list[str], probe_source: Path) -> list[str]:
    """Drop options this clang does not know, without compiling for each one.

    The recorded command line comes from Chromium's clang. Stage B may use a
    different clang, so options that revision does not know have to go. Finding
    them with the retry loop in run_with_unknown_option_retry costs a full
    compile per option; a syntax-only pass over one source finds them cheaply.
    Unknown-option messages are the only thing handled here: a real compile
    error leaves the arguments untouched so the normal path reports it.
    """
    current = list(arguments)
    for _ in range(64):
        result = subprocess.run(
            current + ["-fsyntax-only", "-MF", os.devnull, str(probe_source)],
            text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        if result.returncode == 0:
            return current
        match = UNKNOWN_OPTION.search(result.stdout)
        if not match:
            return current
        unsupported = match.group(1)
        filtered = []
        for argument in current:
            if argument == unsupported:
                # -mllvm and -Xclang take the option as the next argument.
                if filtered and filtered[-1] in ("-mllvm", "-Xclang"):
                    filtered.pop()
                continue
            filtered.append(argument)
        if filtered == current:
            return current
        print(f"stage B: dropping unsupported clang option {unsupported}",
              flush=True)
        current = filtered
    return current


def compile_wrapper(wrapper: Path, bundle: Path, flags: dict,
                    obj_dir: Path) -> list[Path]:
    arguments = compile_arguments(wrapper, bundle, flags)
    sources = wrapper_sources(wrapper, flags)
    if sources:
        arguments = prune_unknown_options(arguments, sources[0])

    objects = []
    for source in sources:
        relative = source.relative_to(wrapper)
        output = obj_dir / (str(relative).replace("/", "_") + ".o")
        output.parent.mkdir(parents=True, exist_ok=True)
        run_with_unknown_option_retry(
            arguments + ["-c", str(source), "-o", str(output)])
        objects.append(output)
    return objects


def link_wrapper(wrapper: Path, bundle: Path, compile_flags: dict,
                 link_flags: dict, objects: list[Path], output: Path,
                 shared: bool = True):
    """Link ``objects`` against the bundle.

    With ``shared`` false the result is a plain executable, which is what the
    native tests under third_party/libwebrtc/tests use.
    """
    arguments = shlex.split(link_flags["command"])
    arguments[0] = os.environ.get("CXX", "clang++")
    arguments = rewrite_arguments(arguments, compile_flags["source_root"],
                                  wrapper, compile_flags["webrtc_src_root"],
                                  compile_flags["out_dir"], bundle)

    filtered = [arguments[0]]
    libraries = []
    skip_next = False
    # Keep --sysroot (merging the two-argument form) so that libc, libm, and
    # the X11/GLib libraries come from the bundle's sysroot instead of the
    # build host. Otherwise the shared library picks up the host's newer glibc
    # symbol versions and cannot be loaded on older distributions.
    merged = []
    index = 0
    while index < len(arguments):
        if arguments[index] == "--sysroot" and index + 1 < len(arguments):
            merged.append("--sysroot=" + arguments[index + 1])
            index += 2
        else:
            merged.append(arguments[index])
            index += 1
    arguments = merged

    for argument in arguments[1:]:
        if skip_next:
            skip_next = False
            continue
        if argument == "-o":
            skip_next = True
            continue
        if argument in ("-Wl,--version-script", "-Wl,--dynamic-list"):
            skip_next = True
            continue
        if argument == "-L":
            skip_next = True
            continue
        if not shared and (argument == "-shared" or
                           argument.startswith("-Wl,-soname=")):
            continue
        if argument.startswith("-L"):
            continue
        if argument in ("-Wl,--whole-archive", "-Wl,--no-whole-archive",
                        "-Wl,--start-group", "-Wl,--end-group"):
            continue
        if argument.startswith("-Wl,--version-script=") or \
                argument.startswith("-Wl,--dynamic-list="):
            continue
        if argument.startswith("-Wl,--crel") or \
                argument.startswith("-Wl,--allow-experimental-crel"):
            continue
        if argument.startswith("-Wl,-rpath-link,") or \
                argument.startswith("-Wl,-rpath,"):
            continue
        if argument.endswith(".o") or argument.endswith(".a"):
            continue
        if argument.startswith("/") and ".so" in argument:
            continue
        if argument.startswith("-l"):
            libraries.append(argument)
            continue
        if argument.startswith("-"):
            filtered.append(argument)

    bundle_libs = [
        str(bundle / "lib" / "libwebrtc_bundle.a"),
        str(bundle / "lib" / "libc++.a"),
        str(bundle / "lib" / "libc++abi.a"),
    ]
    run_with_unknown_option_retry(
        filtered + [str(item) for item in objects] +
        ["-Wl,--start-group"] + bundle_libs + ["-Wl,--end-group"] +
        libraries + ["-o", str(output)])


def package(wrapper: Path, library: Path, output: Path) -> Path:
    if output.exists():
        output.unlink()
    root = "libwebrtc-linux-x64-release"
    with zipfile.ZipFile(output, "w", zipfile.ZIP_DEFLATED) as archive:
        archive.write(library, f"{root}/lib/libwebrtc.so")
        for path in (wrapper / "include").rglob("*"):
            if path.is_file():
                archive.write(path, f"{root}/include/{path.relative_to(wrapper / 'include')}")
        for name in ("LICENSE", "NOTICE"):
            path = wrapper / name
            if path.is_file():
                archive.write(path, f"{root}/{name}")
    return output


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--work-dir", default=str(CACHE_DIR / "stage-b"))
    parser.add_argument("--output", default="")
    parser.add_argument("--bundle", default="",
                        help="local stage A bundle archive (skips the release download)")
    parser.add_argument("--no-verify", action="store_true")
    args = parser.parse_args()

    versions = json.loads(VERSIONS_PATH.read_text())
    work = Path(args.work_dir).resolve()
    work.mkdir(parents=True, exist_ok=True)

    bundle_archive = fetch_bundle(versions, args.bundle)
    bundle = extract_bundle(bundle_archive, versions)
    flags_dir = bundle / "flags"
    compile_flags = json.loads((flags_dir / "compile.json").read_text())
    link_flags = json.loads((flags_dir / "link.json").read_text())

    wrapper = work / "wrapper"
    clone_at(versions["repositories"]["wrapper"]["url"],
             versions["repositories"]["wrapper"]["commit"], wrapper)
    for patch in PATCHES:
        run(["git", "apply", "--ignore-whitespace",
             str(LIBWEBRTC_DIR / "patches" / patch)], cwd=wrapper)

    obj_dir = work / "obj"
    if obj_dir.exists():
        shutil.rmtree(obj_dir)
    obj_dir.mkdir(parents=True)
    objects = compile_wrapper(wrapper, bundle, compile_flags, obj_dir)

    output_dir = work / "out"
    output_dir.mkdir(parents=True, exist_ok=True)
    library = output_dir / "libwebrtc.so"
    link_wrapper(wrapper, bundle, compile_flags, link_flags, objects, library)

    if not args.no_verify:
        run([sys.executable, str(HERE.parent / "verify.py"),
             "--bundle", str(bundle), "--library", str(library)])

    artifact = Path(args.output).resolve() if args.output else \
        output_dir / "libwebrtc-linux-x64-release.zip"
    package(wrapper, library, artifact)
    print(f"asset: {artifact}")
    print(f"sha256: {sha256(artifact)}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
