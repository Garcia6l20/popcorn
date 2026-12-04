import json
import tomllib
from pathlib import Path

import pytest
from pcons.core.errors import ConfigureError

from popcorn_build.check import stages
from popcorn_build.options import switch

PYPROJECT = Path(__file__).resolve().parents[3] / "pyproject.toml"


@pytest.fixture(autouse=True)
def fresh_variables(monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.setattr("pcons.core.vars._cli_vars", None)
    monkeypatch.delenv("PCONS_VARS", raising=False)
    monkeypatch.delenv("POPCORN_BUILD_TESTS", raising=False)


@pytest.mark.parametrize(
    ("raw", "expected"),
    [
        ("ON", True),
        ("on", True),
        ("1", True),
        ("yes", True),
        ("OFF", False),
        ("Off", False),
        ("0", False),
        ("no", False),
    ],
)
def test_a_switch_takes_the_pcons_boolean_spellings_in_any_case(
    monkeypatch: pytest.MonkeyPatch, raw: str, expected: bool
) -> None:
    monkeypatch.setenv("POPCORN_BUILD_TESTS", raw)
    assert switch("POPCORN_BUILD_TESTS", "tests") is expected


@pytest.mark.parametrize("raw", ["maybe", "", "2"])
def test_any_other_switch_value_stops_the_configure(
    monkeypatch: pytest.MonkeyPatch, raw: str
) -> None:
    monkeypatch.setenv("POPCORN_BUILD_TESTS", raw)
    with pytest.raises(ConfigureError, match=r"POPCORN_BUILD_TESTS=.*is not a boolean"):
        switch("POPCORN_BUILD_TESTS", "tests")


def test_the_package_build_turns_tests_and_examples_off() -> None:
    variables = tomllib.loads(PYPROJECT.read_text())["tool"]["pcons"]["variables"]
    assert variables == {"POPCORN_BUILD_TESTS": "OFF", "POPCORN_BUILD_EXAMPLES": "OFF"}


def test_a_package_build_variable_off_reads_as_off(monkeypatch: pytest.MonkeyPatch) -> None:
    variables = tomllib.loads(PYPROJECT.read_text())["tool"]["pcons"]["variables"]
    monkeypatch.setenv("PCONS_VARS", json.dumps(variables))
    assert switch("POPCORN_BUILD_TESTS", "tests") is False
    assert switch("POPCORN_BUILD_EXAMPLES", "examples") is False


@pytest.mark.parametrize("raw", [True, False])
def test_a_toml_bool_is_refused_with_the_switch_name(
    monkeypatch: pytest.MonkeyPatch, raw: bool
) -> None:
    monkeypatch.setenv("PCONS_VARS", json.dumps({"POPCORN_BUILD_TESTS": raw}))
    with pytest.raises(ConfigureError, match=r"POPCORN_BUILD_TESTS.*must be strings"):
        switch("POPCORN_BUILD_TESTS", "tests")


def test_an_unset_switch_is_on() -> None:
    assert switch("POPCORN_BUILD_TESTS", "tests") is True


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
