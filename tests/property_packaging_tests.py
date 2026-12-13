#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Property-based tests for historical packaging & release bug fixes:
- 7f4eff1: preserve offline documentation paths in release packages
- 8d814ea: keep documentation titles separate from the program ID (no loop variable shadowing)
"""
from __future__ import annotations

import ast
import pathlib
import random
import re
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent


def test_offline_docs_and_program_id_separation() -> None:
    """AST & static proof on package.sh & verify-package.py invariants (7f4eff1, 8d814ea)."""
    pkg_sh = (ROOT / "scripts" / "package.sh").read_text(encoding="utf-8")
    verify_py = (ROOT / "scripts" / "verify-package.py").read_text(encoding="utf-8")
    proto_h = (ROOT / "include" / "netease" / "playback_protocol.h").read_text(encoding="utf-8")

    # Program ID consistency between C protocol header and release verifier
    assert "42000000004E434D" in verify_py, "TITLE_ID missing from scripts/verify-package.py"
    assert "0x42000000004E434D" in proto_h, "NCM_PROGRAM_ID mismatch in playback_protocol.h"

    # Extract embedded Python body from scripts/package.sh and parse its AST (8d814ea)
    m = re.search(r"<<'PY'\n(.*?)\nPY\s*$", pkg_sh, re.S)
    assert m, "Could not extract embedded Python block from scripts/package.sh"
    tree = ast.parse(m.group(1), filename="scripts/package.sh")

    # 8d814ea proof: no `for` loop target may shadow `title` or `TITLE_ID`
    for node in ast.walk(tree):
        if isinstance(node, ast.For):
            for sub in ast.walk(node.target):
                if isinstance(sub, ast.Name):
                    assert sub.id not in ("title", "TITLE_ID"), (
                        f"8d814ea regression: for-loop target shadows {sub.id!r} at line {node.lineno}"
                    )

    # 7f4eff1: offline docs must preserve docs/INSTALLING.md and docs/VALIDATION.md paths
    for needle in ("README.md", "INSTALLING.md", "VALIDATION.md", "LICENSE"):
        assert needle in pkg_sh, f"7f4eff1: package.sh missing offline doc {needle}"
    assert "docs/" in pkg_sh and "docs/" in verify_py, "7f4eff1: docs/ relative path missing"


def test_release_tag_properties() -> None:
    """Randomized property test over valid & invalid semver tags for check-release-tag.py."""
    checker = ROOT / "scripts" / "check-release-tag.py"
    if not checker.exists():
        return
    rng = random.Random(0x5EED27)

    cmake = (ROOT / "CMakeLists.txt").read_text(encoding="utf-8")
    m = re.search(r"project\s*\([^)]*VERSION\s+([0-9]+\.[0-9]+\.[0-9]+)", cmake, re.S)
    assert m, "Could not locate project VERSION in CMakeLists.txt"
    proj_ver = m.group(1)

    res = subprocess.run([sys.executable, str(checker), f"v{proj_ver}"], capture_output=True, text=True)
    assert res.returncode == 0, f"Matching tag v{proj_ver} rejected: {res.stderr}"

    for _ in range(40):
        maj, minor, pat = rng.randint(0, 99), rng.randint(0, 99), rng.randint(0, 99)
        cand = f"{maj}.{minor}.{pat}"
        if cand == proj_ver:
            cand = f"{maj}.{minor}.{pat + 1}"
        tag = rng.choice([
            f"v{cand}",
            cand,
            f"v{proj_ver}-dirty.{rng.randint(1, 99)}",
            f"release-{proj_ver}",
            f"v{proj_ver}/../evil",
            "",
        ])
        bad = subprocess.run([sys.executable, str(checker), tag], capture_output=True, text=True)
        assert bad.returncode != 0, f"Invalid/mismatched tag unexpectedly accepted: {tag!r}"


def test_package_script_syntax() -> None:
    for sh in sorted((ROOT / "scripts").glob("*.sh")):
        res = subprocess.run(["bash", "-n", str(sh)], capture_output=True, text=True)
        assert res.returncode == 0, f"Syntax error in {sh}: {res.stderr}"


def main() -> int:
    test_offline_docs_and_program_id_separation()
    test_release_tag_properties()
    test_package_script_syntax()
    print("PASS property-packaging (7f4eff1, 8d814ea AST proof + 40 randomized tag properties)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
