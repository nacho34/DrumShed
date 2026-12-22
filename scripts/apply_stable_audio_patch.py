#!/usr/bin/env python3
"""Apply the DrumShed CLI and ignore-rule patch to the pinned SA3 submodule."""

from __future__ import annotations

import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SA3 = ROOT / "third_party" / "stable-audio-3"
PATCH = ROOT / "patches" / "stable-audio-3" / "local-overrides.patch"
EXPECTED_COMMIT = "4007b6f2987bcb760626c2b4ae3e3541753984e9"


def git(*args: str, check: bool = True) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        ["git", "-C", str(SA3), *args],
        text=True,
        capture_output=True,
        check=check,
    )


def main() -> int:
    if not (SA3 / ".git").exists() or not PATCH.is_file():
        print("Initialize the Stable Audio submodule before applying its patch.", file=sys.stderr)
        return 1

    revision = git("rev-parse", "HEAD").stdout.strip()
    if revision != EXPECTED_COMMIT:
        print(
            f"Stable Audio is at {revision}, expected pinned revision {EXPECTED_COMMIT}. "
            "Update the patch before changing the submodule revision.",
            file=sys.stderr,
        )
        return 1

    # The stored patch uses zero-context hunks because its upstream context
    # includes whitespace-only lines. Tell Git explicitly to accept that format.
    reverse = git("apply", "--unidiff-zero", "--reverse", "--check", str(PATCH), check=False)
    if reverse.returncode == 0:
        print("Stable Audio DrumShed patch is already applied.")
        return 0

    forward = git("apply", "--unidiff-zero", "--check", str(PATCH), check=False)
    if forward.returncode != 0:
        print(forward.stderr.strip() or "Stable Audio patch does not apply cleanly.", file=sys.stderr)
        return 1

    git("apply", "--unidiff-zero", str(PATCH))
    print("Applied DrumShed Stable Audio CLI and ignore-rule patch.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
