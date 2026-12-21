#!/usr/bin/env python3
"""Reject standard library types in headers added by the wrapper patches.

libwebrtc.so is built with libc++ (use_custom_libcxx=true) while the flutter
plugin is built with the system libstdc++. A std::function, std::string or
container that crosses the library boundary is read with the other standard
library's layout and crashes at runtime; virtual functions hide that mismatch
from the linker. The patched public headers may therefore only exchange POD
types and ref-counted interfaces (RefCountInterface + scoped_refptr).

The check scans the '+' lines that patches 01-04 add under include/.

Usage:
  scripts/check_patch_api.py
"""

from __future__ import annotations

import re
import sys
from pathlib import Path

HERE = Path(__file__).resolve()
LIBWEBRTC_DIR = HERE.parents[1]
sys.path.insert(0, str(LIBWEBRTC_DIR / "scripts"))

import stage_b

FORBIDDEN = re.compile(
    r"\bstd::(function|string|vector|map|unordered_map|set|optional|"
    r"shared_ptr|unique_ptr|deque|list|pair)\b")


def check_patch(patch: Path) -> list[str]:
    failures = []
    target = ""
    in_include = False
    for line in patch.read_text().splitlines():
        if line.startswith("+++ b/"):
            target = line[6:]
            in_include = target.startswith("include/")
            continue
        if not in_include or not line.startswith("+"):
            continue
        code = line[1:].lstrip()
        if code.startswith(("//", "*", "/*")):
            continue
        match = FORBIDDEN.search(code)
        if match:
            failures.append(f"{patch.name}: {match.group(0)} in {target}: "
                            f"{code}")
    return failures


def main() -> int:
    failures = []
    for patch_name in stage_b.PATCHES:
        failures.extend(check_patch(LIBWEBRTC_DIR / "patches" / patch_name))
    if failures:
        print("the patched public headers may not use standard library "
              "types:", file=sys.stderr)
        for failure in failures:
            print(f"  {failure}", file=sys.stderr)
        return 1
    print("ok: no standard library types in patched include/ headers")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
