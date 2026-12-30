#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Daily local gate: cloud pair, role matrix, resource checks."""

from __future__ import annotations

import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def run_py(rel: str) -> None:
    path = ROOT / rel
    print(f"=== {rel} ===", flush=True)
    r = subprocess.run([sys.executable, str(path)])
    if r.returncode != 0:
        sys.exit(r.returncode)


def main() -> None:
    run_py("local/cloud_pair.py")
    run_py("local/matrix.py")
    run_py("perf/resources.py")
    print("ALL LOCAL TESTS PASSED")


if __name__ == "__main__":
    main()
