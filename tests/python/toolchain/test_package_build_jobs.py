import tomllib
from pathlib import Path

PYPROJECT = Path(__file__).resolve().parents[3] / "pyproject.toml"
JOB_CAP = 8


def test_the_package_build_caps_its_ninja_jobs() -> None:
    config = tomllib.loads(PYPROJECT.read_text())["tool"]["pcons"]
    assert config["jobs"] == JOB_CAP
