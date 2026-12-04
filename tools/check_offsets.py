#!/usr/bin/env python3
"""Sanity-check the REBASE() addresses in src/core/roblox/offsets/client.hpp.

A dump that silently loses an entry, or a value that was never a code address
(0, or far outside the module image), breaks the scheduler hook in a way that
looks like a hang: every offset read returns garbage and GetJobByTypeName just
returns 0. This catches that before the DLL is injected.

Run: python tools/check_offsets.py
"""
from __future__ import annotations

import re
from pathlib import Path
import sys

HEADER = Path(__file__).resolve().parent.parent / "src" / "core" / "roblox" / "offsets" / "client.hpp"

# The Roblox player module is well under 2 GB; addresses above this are not
# RVA of anything in it, which means a bad paste.
MAX_RVA = 0x80000000
MIN_RVA = 0x1000
# A dump that parses fewer than this many addresses is a broken dump, not a
# short one: the file has had 100+ for the whole life of the project.
MIN_ENTRIES = 50

REBASE_RE = re.compile(r"\b(\w+)\s*=\s*REBASE\(0x([0-9A-Fa-f]+)\)", re.MULTILINE)


def collect(text: str) -> list[tuple[str, int]]:
    return [(name, int(value, 16)) for name, value in REBASE_RE.findall(text)]


def main() -> int:
    if not HEADER.is_file():
        print(f"missing {HEADER}")
        return 2

    entries = collect(HEADER.read_text(encoding="utf-8"))
    problems: list[str] = []

    if len(entries) < MIN_ENTRIES:
        problems.append(f"parsed only {len(entries)} REBASE entries, expected at least {MIN_ENTRIES}")

    for name, value in entries:
        if value == 0:
            problems.append(f"{name} is 0")
        elif value < MIN_RVA:
            problems.append(f"{name} = 0x{value:X} is below the module base range")
        elif value > MAX_RVA:
            problems.append(f"{name} = 0x{value:X} is beyond the module range")

    for problem in problems:
        print(problem)

    print(f"checked {len(entries)} REBASE offsets, {len(problems)} problem(s)")
    return 1 if problems else 0


if __name__ == "__main__":
    raise SystemExit(main())
