#!/usr/bin/env python3
"""Generate unipar's single-header distribution (`unipar.hpp`) from `include/` and `src/`."""
from pathlib import Path
import re

root = Path(__file__).resolve().parent.parent
seen = set()
local_include = re.compile(r'^#include\s+[<"]([^>"]+)[>"]\s*$')

search_dirs = [root / "include", root / "src"]


def resolve_local(current_dir: Path, target: str):
    rel = (current_dir / target).resolve()
    if rel.exists() and root in rel.parents:
        return rel
    for base in search_dirs:
        cand = (base / target).resolve()
        if cand.exists() and root in cand.parents:
            return cand
    return None


def expand(path: Path):
    path = path.resolve()
    if path in seen:
        return []
    seen.add(path)
    lines = ["", f"// {path.relative_to(root).as_posix()}"]
    for line in path.read_text().splitlines():
        if line.strip() == "#pragma once":
            continue
        if match := local_include.match(line):
            target = resolve_local(path.parent, match.group(1))
            if target is not None:
                lines.extend(expand(target))
                continue
        lines.append(line)
    return lines


license_lines = ["/*", (root / "LICENSE").read_text().rstrip(), "*/"]
header = [
    "#pragma once",
    *license_lines,
    "",
    "#ifndef UNIPAR_HEADER_ONLY",
    "#define UNIPAR_HEADER_ONLY 1",
    "#endif",
]

body = list(expand(root / "include" / "unipar" / "unipar.hpp"))
for unit in ("slab.cpp", "simd.cpp", "poller.cpp", "scheduler.cpp", "process.cpp"):
    body.extend(expand(root / "src" / unit))

(root / "unipar.hpp").write_text("\n".join(header + body) + "\n")
