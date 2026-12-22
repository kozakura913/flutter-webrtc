#!/usr/bin/env python3
"""Check a patched libwebrtc build against the stage A reference.

The symbol comparison is the important guard: the wrapper patch must only add
public symbols. The dependency and smoke-test checks are best effort because
the PoC runs on a stock GitHub runner.
"""

from __future__ import annotations

import argparse
import re
import subprocess
import sys
from pathlib import Path


def run(command: list[str]) -> str:
    return subprocess.check_output(command, text=True, stderr=subprocess.STDOUT)


# Linker-generated section markers. They are not part of the wrapper API and
# whether they end up in .dynsym depends on the linker version (ld.lld 21 no
# longer exports them), so ignore them when comparing exports.
LINKER_SYMBOLS = {
    "__bss_start",
    "_edata",
    "_end",
    "__init_array_start",
    "__init_array_end",
    "__fini_array_start",
    "__fini_array_end",
    "__preinit_array_start",
    "__preinit_array_end",
}


def defined_symbols(library: Path) -> set[str]:
    output = run(["nm", "-D", "--defined-only", str(library)])
    symbols = set()
    for line in output.splitlines():
        parts = line.split()
        if len(parts) >= 3:
            symbol = parts[-1].split("@")[0]
            if symbol not in LINKER_SYMBOLS:
                symbols.add(symbol)
    return symbols


def undefined_symbols(library: Path) -> set[str]:
    output = run(["nm", "-D", "--undefined-only", str(library)])
    return {line.split()[-1].split("@")[0] for line in output.splitlines()
            if line.split()}


def dependencies(library: Path) -> set[str]:
    output = run(["ldd", str(library)])
    names = set()
    for line in output.splitlines():
        match = re.match(r"\s*(\S+)\s+=>", line)
        if match:
            names.add(match.group(1))
    return names


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--bundle", required=True)
    parser.add_argument("--library", required=True)
    parser.add_argument("--reference", default="")
    parser.add_argument("--smoke-test", default="")
    args = parser.parse_args()

    bundle = Path(args.bundle)
    library = Path(args.library)
    reference = Path(args.reference) if args.reference else \
        bundle / "reference" / "libwebrtc.so"

    if not library.is_file():
        print(f"missing library: {library}", file=sys.stderr)
        return 1

    failures = []
    if reference.is_file():
        before = defined_symbols(reference)
        after = defined_symbols(library)
        missing = sorted(before - after)
        if missing:
            failures.append("missing symbols from the reference:\n" +
                            "\n".join(missing[:50]))
        added = sorted(after - before)
        print(f"symbols: {len(before)} reference, {len(after)} patched, "
              f"{len(added)} added")
        expected = (
            "SetEncodedVideoFrameObserver",
            "SetEncodedAudioFrameObserver",
            "SetEncodedVideoFrameDecodingEnabled",
            "RequestKeyFrame",
            "CreateEncoded",
            "PassthroughH264",
            "PassthroughAV1",
        )
        if not any(any(name in symbol for name in expected) for symbol in added):
            print("warning: none of the expected new symbols were exported")

    allowed = {
        "libc.so.6", "libm.so.6", "libpthread.so.0", "libdl.so.2",
        "librt.so.1", "libgcc_s.so.1", "libstdc++.so.6",
    }
    extra = dependencies(library) - allowed
    if extra:
        print("warning: unexpected shared library dependencies: " +
              ", ".join(sorted(extra)))
    unresolved = undefined_symbols(library)
    print(f"undefined dynamic symbols: {len(unresolved)}")

    if args.smoke_test:
        result = subprocess.run([args.smoke_test], text=True)
        if result.returncode != 0:
            failures.append(f"smoke test failed with {result.returncode}")
    else:
        print("smoke test: skipped (no --smoke-test binary)")

    if failures:
        for failure in failures:
            print(f"FAILED: {failure}", file=sys.stderr)
        return 1
    print("verify: ok")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
