#!/usr/bin/env python3
"""Expand Silk's internal includes once and preserve system includes verbatim."""
from pathlib import Path
import re

root = Path(__file__).resolve().parent.parent
seen = set()
local_include = re.compile(r'^#include "([^"]+)"\s*$')


def expand(path):
    if path in seen:
        return []
    seen.add(path)
    lines = ["", f"// {path.relative_to(root).as_posix()}"]
    for line in path.read_text().splitlines():
        if line == "#pragma once":
            continue
        if match := local_include.match(line):
            lines.extend(expand((path.parent / match[1]).resolve()))
        else:
            lines.append(line)
    return lines


license_lines = ["/*", (root / "LICENSE").read_text().rstrip(), "*/"]
contents = ["#pragma once", *license_lines, *expand(root / "include" / "silk" / "silk.hpp")]
(root / "silk.hpp").write_text("\n".join(contents) + "\n")
