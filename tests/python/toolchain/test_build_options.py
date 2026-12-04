import json
import tomllib
from pathlib import Path

import pytest

from popcorn_build.check import stages
from popcorn_build.options import switch

PYPROJECT = Path(__file__).resolve().parents[3] / "pyproject.toml"


@pytest.fixture(autouse=True)
def fresh_variables(monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.setattr("pcons.core.vars._cli_vars", None)
    monkeypatch.delenv("PCONS_VARS", raising=False)
    monkeypatch.delenv("POPCORN_BUILD_TESTS", raising=False)
    monkeypatch.delenv("PCONS_BUILD_WHEEL", raising=False)


def test_the_package_build_table_sets_no_switch() -> None:
    table = tomllib.loads(PYPROJECT.read_text())["tool"]["pcons"]
    assert "variables" not in table


def test_a_wheel_build_leaves_the_switches_off(monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.setenv("PCONS_VARS", json.dumps({"PCONS_BUILD_WHEEL": "1"}))
    assert switch("POPCORN_BUILD_TESTS", "tests") is False
    assert switch("POPCORN_BUILD_EXAMPLES", "examples") is False


def test_a_build_that_is_not_a_wheel_build_has_the_switches_on() -> None:
    assert switch("POPCORN_BUILD_TESTS", "tests") is True
    assert switch("POPCORN_BUILD_EXAMPLES", "examples") is True


def test_an_explicit_switch_wins_in_a_wheel_build(monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.setenv(
        "PCONS_VARS", json.dumps({"PCONS_BUILD_WHEEL": "1", "POPCORN_BUILD_TESTS": "ON"})
    )
    assert switch("POPCORN_BUILD_TESTS", "tests") is True
    assert switch("POPCORN_BUILD_EXAMPLES", "examples") is False


def test_an_explicit_off_wins_outside_a_wheel_build(monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.setenv("PCONS_VARS", json.dumps({"POPCORN_BUILD_TESTS": "OFF"}))
    assert switch("POPCORN_BUILD_TESTS", "tests") is False
    assert switch("POPCORN_BUILD_EXAMPLES", "examples") is True


def test_an_off_switch_is_announced_on_stderr(
    monkeypatch: pytest.MonkeyPatch, capsys: pytest.CaptureFixture[str]
) -> None:
    monkeypatch.setenv("POPCORN_BUILD_TESTS", "OFF")
    switch("POPCORN_BUILD_TESTS", "tests")
    assert capsys.readouterr().err == (
        "popcorn: POPCORN_BUILD_TESTS=OFF, tests not built, pass POPCORN_BUILD_TESTS=ON for them\n"
    )


@pytest.mark.parametrize("asan", [False, True])
def test_the_gate_builds_with_tests_and_examples_on(asan: bool) -> None:
    build = dict(stages(asan))["build"]
    assert "POPCORN_BUILD_TESTS=ON" in build
    assert "POPCORN_BUILD_EXAMPLES=ON" in build


@pytest.mark.parametrize("asan", [False, True])
def test_fail_fast_stops_every_test_stage_at_its_first_failure(asan: bool) -> None:
    gate = stages(asan, fail_fast=True)
    assert "--stop-on-fail" in dict(gate)["test"]
    pytest_stages = [command for _, command in gate if "pytest" in command]
    assert all("-x" in command for command in pytest_stages)
    assert len(pytest_stages) >= (0 if asan else 2)


@pytest.mark.parametrize("asan", [False, True])
def test_the_gate_of_record_runs_every_test(asan: bool) -> None:
    for _, command in stages(asan):
        assert "-x" not in command
        assert "--stop-on-fail" not in command


def test_the_docs_stage_builds_the_site_before_the_pytest_stage_that_tests_it() -> None:
    names = [name for name, _ in stages(False)]
    assert names.index("docs") < names.index("pytest")


def test_the_asan_gate_has_no_docs_stage() -> None:
    assert [name for name, _ in stages(True)] == ["build", "test"]
