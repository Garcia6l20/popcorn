"""The `pytest` console script from the repository root imports `popcorn_build` for the conftest."""

from __future__ import annotations

import os
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
API_TEST = "tests/python/api/test_support.py"


def test_the_pytest_script_collects_a_test_with_no_pythonpath() -> None:
    env = {key: value for key, value in os.environ.items() if key != "PYTHONPATH"}
    script = Path(sys.executable).parent / "pytest"
    done = subprocess.run(
        [str(script), "-q", "-p", "no:cacheprovider", "--collect-only", API_TEST],
        cwd=ROOT,
        env=env,
        capture_output=True,
        text=True,
        timeout=60,
    )
    assert done.returncode == 0, done.stdout + done.stderr
    assert "tests collected" in done.stdout
