#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Generate unipar's single-header distribution (`unipar.hpp`) from `cpp/include/` and `cpp/src/`."""

from pathlib import Path
import re
import sys

root = Path(__file__).resolve().parent.parent
seen: set[Path] = set()
local_include = re.compile(r'^#include\s+[<"]([^>"]+)[>"]\s*$')

search_dirs = [root / "cpp" / "include", root / "cpp" / "src"]


def resolve_local(current_dir: Path, target: str) -> Path | None:
    rel = (current_dir / target).resolve()
    if rel.exists() and root in rel.parents:
        return rel
    for base in search_dirs:
        cand = (base / target).resolve()
        if cand.exists() and root in cand.parents:
            return cand
    return None


def expand(path: Path) -> list[str]:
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


def main() -> None:
    out_path = Path(sys.argv[1]) if len(sys.argv) > 1 else root / "build" / "unipar.hpp"
    out_path.parent.mkdir(parents=True, exist_ok=True)
    license_lines = ["/*", (root / "LICENSE").read_text().rstrip(), "*/"]
    header = [
        "// SPDX-License-Identifier: MIT",
        "#pragma once",
        *license_lines,
        "",
        "#ifndef UNIPAR_HEADER_ONLY",
        "#define UNIPAR_HEADER_ONLY 1",
        "#endif",
    ]
    body = list(expand(root / "cpp" / "include" / "unipar" / "unipar.hpp"))
    for unit in ("slab.cpp", "simd.cpp", "poller.cpp", "scheduler.cpp", "process.cpp"):
        body.extend(expand(root / "cpp" / "src" / unit))
    out_path.write_text("\n".join(header + body) + "\n")


if __name__ == "__main__":
    main()
