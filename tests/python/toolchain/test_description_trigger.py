"""The gate runs the description tests only when the branch touched their inputs."""

from __future__ import annotations

import subprocess
from pathlib import Path

import pytest
from click.testing import CliRunner

from popcorn_build import check, description_trigger
from popcorn_build.description_trigger import (
    ALWAYS_RUN,
    DESCRIPTION_TESTS,
    Decision,
    changes,
    decide,
    describe,
    ignored_tests,
    parser_inputs,
    plan,
)

ROOT = Path(__file__).resolve().parents[3]
SKIPPED = Decision(False, False, "no description input changed")
PARSER_ONLY = Decision(False, True, "x")
EVERYTHING = Decision(True, True, "x")


INPUT_FILES = [
    "python/popcorn/stm32/description/stm32u5.toml",
    "tests/python/description/golden/test_description_golden_shipped.py",
    "tests/data/stm32/some.svd",
    "tests/data/desc/some.json",
    "data/schema/part_description.schema.json",
    "popcorn_build/cmsis_dirs.py",
    "popcorn_build/part_sweep.py",
    "deps.toml",
    "popcorn_build/check.py",
    "popcorn_build/description_trigger.py",
    "tests/build_memo.py",
    "tests/conftest.py",
    "python/popcorn/_errors.py",
]
PARSER_FILES = [
    "native/src/core/description.cpp",
    "native/include/popcorn/core/description.hpp",
    "native/src/bind/description.cpp",
    "native/src/bind/description.hpp",
    "python/popcorn/_part_description.py",
    "native/include/popcorn/core/types.hpp",
    "native/include/popcorn/core/errors.hpp",
    "native/src/bind/casters.hpp",
]


@pytest.mark.parametrize("path", INPUT_FILES)
def test_a_description_input_runs_every_description_test(path: str) -> None:
    decision = decide([path], override=False)
    assert (decision.pure, decision.parser) == (True, True)


@pytest.mark.parametrize("path", PARSER_FILES)
def test_a_native_parser_file_runs_only_the_parser_tests(path: str) -> None:
    decision = decide(["docs/guide.md", path], override=False, parser_paths=parser_inputs(ROOT))
    assert (decision.pure, decision.parser) == (False, True)


def test_the_parser_inputs_are_the_sources_and_the_headers_they_include() -> None:
    assert set(parser_inputs(ROOT)) >= set(PARSER_FILES)


def test_the_parser_inputs_follow_the_includes_of_a_tree(tmp_path: Path) -> None:
    native = tmp_path / "native"
    (native / "include" / "popcorn" / "core").mkdir(parents=True)
    (native / "src" / "core").mkdir(parents=True)
    (native / "include" / "popcorn" / "core" / "description.hpp").write_text(
        '#include "popcorn/core/types.hpp"\n#include <vector>\n'
    )
    (native / "include" / "popcorn" / "core" / "types.hpp").write_text('#include "deep.hpp"\n')
    (native / "include" / "popcorn" / "core" / "deep.hpp").write_text("")
    (native / "include" / "popcorn" / "core" / "unrelated.hpp").write_text("")
    inputs = parser_inputs(tmp_path)
    assert "native/include/popcorn/core/types.hpp" in inputs
    assert "native/include/popcorn/core/deep.hpp" in inputs
    assert "native/include/popcorn/core/unrelated.hpp" not in inputs


@pytest.mark.parametrize(
    "paths",
    [
        [],
        ["docs/guide.md", "native/src/core/machine.cpp", "tests/python/api/test_x.py"],
        ["python/popcorn/stm32x/a.py", "deps.toml.bak", "tests/python/descriptions/a.py"],
        ["native/src/core/description_cache.cpp"],
    ],
)
def test_a_change_outside_the_inputs_skips_the_description_tests(paths: list[str]) -> None:
    decision = decide(paths, override=False)
    assert (decision.pure, decision.parser) == (False, False)
    assert decision.reason == "no description input changed"


def test_an_input_among_other_files_runs_everything() -> None:
    changed = ["docs/guide.md", "native/src/core/description.cpp", "deps.toml"]
    decision = decide(changed, override=False)
    assert (decision.pure, decision.parser) == (True, True)
    assert decision.reason.startswith("1 description input")


def test_the_override_runs_everything_on_an_empty_diff() -> None:
    decision = decide([], override=True)
    assert (decision.pure, decision.parser) == (True, True)
    assert decision.reason == "--descriptions given"


def _test_files() -> list[str]:
    root = ROOT / DESCRIPTION_TESTS
    return sorted(path.relative_to(ROOT).as_posix() for path in root.rglob("test_*.py"))


def _ignored(decision: Decision) -> set[str]:
    return {arg.removeprefix("--ignore=") for arg in ignored_tests(ROOT, decision)}


def test_the_files_that_always_run_are_the_ones_that_boot_a_machine_or_read_model_rows() -> None:
    base = DESCRIPTION_TESTS
    assert {
        f"{base}/shipped/test_description_core_cpuid.py",
        f"{base}/shipped/test_description_core_m3.py",
        f"{base}/shipped/test_description_core_m4.py",
        f"{base}/description_build/test_description_build_h573.py",
        f"{base}/description_build/test_description_die_identity.py",
        f"{base}/description_build/test_description_l1_attach.py",
        f"{base}/description_build/test_description_l4_attach.py",
        f"{base}/description_build/test_description_l4_family.py",
    } == ALWAYS_RUN
    assert set(_test_files()) >= ALWAYS_RUN


def test_a_skipped_description_set_ignores_every_file_but_the_always_run_ones() -> None:
    assert _ignored(SKIPPED) == set(_test_files()) - ALWAYS_RUN


def test_the_ignored_arguments_are_existing_files() -> None:
    for arg in ignored_tests(ROOT, SKIPPED):
        assert arg.startswith("--ignore=")
        assert (ROOT / arg.removeprefix("--ignore=")).is_file()


def test_the_always_run_files_are_never_ignored() -> None:
    for decision in (SKIPPED, PARSER_ONLY, EVERYTHING):
        assert not _ignored(decision) & ALWAYS_RUN


def test_the_parser_tests_run_with_the_parser_and_stay_out_without_it() -> None:
    parser_tests = {
        f"{DESCRIPTION_TESTS}/shipped/test_description_shipped.py",
        f"{DESCRIPTION_TESTS}/description_build/test_description_otg_fs_csrst.py",
        f"{DESCRIPTION_TESTS}/description_build/test_description_subfamily_versions.py",
        f"{DESCRIPTION_TESTS}/description_build/test_description_tim15_trigger.py",
        *(path for path in _test_files() if path.startswith(f"{DESCRIPTION_TESTS}/fresh_")),
    }
    assert len(parser_tests) == 8
    assert parser_tests <= _ignored(SKIPPED)
    assert not parser_tests & _ignored(PARSER_ONLY)
    assert _ignored(PARSER_ONLY) == set(_test_files()) - ALWAYS_RUN - parser_tests


BOOTS_A_MACHINE = (
    "Machine(",
    "popcorn.Machine",
    ".machine(",
    "MachineDescription",
    "model_rows",
    "resolve_rows",
    "from popcorn import _core",
    "import popcorn._core",
)


def test_no_file_outside_the_always_run_set_boots_a_machine_or_reads_model_rows() -> None:
    for name in sorted(set(_test_files()) - ALWAYS_RUN):
        text = (ROOT / name).read_text(encoding="utf-8")
        assert [pattern for pattern in BOOTS_A_MACHINE if pattern in text] == [], name


def test_a_full_run_ignores_nothing() -> None:
    assert ignored_tests(ROOT, EVERYTHING) == []


def test_the_pytest_stage_carries_the_ignores() -> None:
    ignores = ["--ignore=tests/python/description/golden/test_x.py"]
    command = dict(check.stages(False, 8, description_ignores=ignores))["pytest"]
    assert command[-2:] == ["tests/docs", ignores[0]]
    assert ignores[0] not in dict(check.stages(False, 8))["pytest"]


def _git(root: Path, *args: str) -> None:
    subprocess.run(
        ["git", "-c", "user.name=t", "-c", "user.email=t@t", *args],
        cwd=root,
        check=True,
        capture_output=True,
    )


@pytest.fixture
def repo(tmp_path: Path) -> Path:
    _git(tmp_path, "init", "-q", "-b", "main")
    (tmp_path / "deps.toml").write_text("a\n")
    (tmp_path / "docs.md").write_text("a\n")
    _git(tmp_path, "add", ".")
    _git(tmp_path, "commit", "-q", "-m", "base")
    return tmp_path


def test_main_with_an_empty_diff_skips(repo: Path) -> None:
    decision, line = plan(repo, override=False)
    assert (decision.pure, decision.parser) == (False, False)
    base = subprocess.run(
        ["git", "rev-parse", "HEAD"], cwd=repo, capture_output=True, text=True, check=True
    ).stdout.strip()
    assert line.startswith("check: descriptions skipped - ")
    assert f"base {base[:12]}" in line


def test_a_committed_input_change_on_a_branch_runs_the_tests(repo: Path) -> None:
    _git(repo, "switch", "-q", "-c", "work")
    (repo / "deps.toml").write_text("b\n")
    _git(repo, "commit", "-q", "-am", "input")
    found = changes(repo)
    assert found is not None
    assert found.paths == ("deps.toml",)
    assert found.uncommitted == 0
    decision, line = plan(repo, override=False)
    assert decision.pure
    assert line.startswith("check: descriptions run - 1 description input(s) changed")


def test_an_unrelated_branch_change_skips(repo: Path) -> None:
    _git(repo, "switch", "-q", "-c", "work")
    (repo / "docs.md").write_text("b\n")
    _git(repo, "commit", "-q", "-am", "docs")
    decision, _ = plan(repo, override=False)
    assert (decision.pure, decision.parser) == (False, False)


def test_uncommitted_and_untracked_changes_count(repo: Path) -> None:
    (repo / "docs.md").write_text("b\n")
    (repo / "popcorn_build").mkdir()
    (repo / "popcorn_build" / "cmsis_dirs.py").write_text("x\n")
    found = changes(repo)
    assert found is not None
    assert found.uncommitted == 2
    decision, line = plan(repo, override=False)
    assert decision.pure
    assert "2 uncommitted" in line


def test_the_override_runs_everything_on_main(repo: Path) -> None:
    decision, line = plan(repo, override=True)
    assert (decision.pure, decision.parser) == (True, True)
    assert line.startswith("check: descriptions run - --descriptions given")


def test_a_repository_with_no_main_runs_everything(tmp_path: Path) -> None:
    _git(tmp_path, "init", "-q", "-b", "trunk")
    (tmp_path / "a").write_text("a\n")
    _git(tmp_path, "add", ".")
    _git(tmp_path, "commit", "-q", "-m", "base")
    decision, line = plan(tmp_path, override=False)
    assert (decision.pure, decision.parser) == (True, True)
    assert line == "check: descriptions run - no main branch to diff against"


def test_the_line_names_a_parser_only_run() -> None:
    line = describe(PARSER_ONLY, None)
    assert line == "check: descriptions parser tests only - x"


def test_the_gate_passes_the_ignores_and_the_flag(monkeypatch: pytest.MonkeyPatch) -> None:
    commands: list[list[str]] = []

    class Done:
        returncode = 0
        stdout = ""

    def fake_run(command: list[str], **_: object) -> Done:
        commands.append(command)
        return Done()

    monkeypatch.setattr(check.subprocess, "run", fake_run)

    def no_changes(root: Path) -> description_trigger.Changes:
        return description_trigger.Changes((), "b" * 40, 0)

    monkeypatch.setattr(description_trigger, "changes", no_changes)
    check.run(False, descriptions=False)
    skipped = next(c for c in commands if "tests/docs" in c)
    commands.clear()
    check.run(False, descriptions=True)
    run_all = next(c for c in commands if "tests/docs" in c)
    assert any(arg.startswith("--ignore=tests/python/description/") for arg in skipped)
    assert not any(arg.startswith("--ignore=") for arg in run_all)


def test_a_moved_input_counts_as_a_deletion_and_an_addition(repo: Path) -> None:
    (repo / "python" / "popcorn" / "stm32").mkdir(parents=True)
    (repo / "python" / "popcorn" / "stm32" / "a.toml").write_text("a\n")
    _git(repo, "add", ".")
    _git(repo, "commit", "-q", "-m", "input")
    _git(repo, "switch", "-q", "-c", "work")
    (repo / "docs").mkdir()
    _git(repo, "mv", "python/popcorn/stm32/a.toml", "docs/a.toml")
    _git(repo, "commit", "-q", "-m", "move out")
    found = changes(repo)
    assert found is not None
    assert found.paths == ("docs/a.toml", "python/popcorn/stm32/a.toml")
    assert plan(repo, override=False)[0].pure


def test_paths_with_spaces_and_non_ascii_characters_arrive_whole(repo: Path) -> None:
    directory = repo / "python" / "popcorn" / "stm32"
    directory.mkdir(parents=True)
    names = ["sp ace.toml", "\u00e9t\u00e9.toml"]
    for name in names:
        (directory / name).write_text("a\n")
    found = changes(repo)
    assert found is not None
    assert set(names) <= {path.rsplit("/", 1)[-1] for path in found.paths}
    assert plan(repo, override=False)[0].pure


def test_a_clone_without_a_local_main_diffs_against_origin_main(repo: Path, tmp_path: Path) -> None:
    clone = tmp_path / "clone"
    _git(tmp_path, "clone", "-q", str(repo), str(clone))
    _git(clone, "branch", "-m", "work")
    (clone / "docs.md").write_text("b\n")
    _git(clone, "commit", "-q", "-am", "docs")
    head = subprocess.run(
        ["git", "rev-parse", "origin/main"], cwd=clone, capture_output=True, text=True, check=True
    ).stdout.strip()
    found = changes(clone)
    assert found is not None
    assert found.base == head
    decision, _ = plan(clone, override=False)
    assert (decision.pure, decision.parser) == (False, False)


def test_a_failing_diff_after_the_base_is_found_runs_everything(
    repo: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    real_git = description_trigger._git  # pyright: ignore[reportPrivateUsage]

    def failing_diff(root: Path, *args: str) -> list[str] | None:
        return None if "diff" in args else real_git(root, *args)

    monkeypatch.setattr(description_trigger, "_git", failing_diff)
    with pytest.raises(description_trigger.DiffError):
        changes(repo)
    decision, line = plan(repo, override=False)
    assert (decision.pure, decision.parser) == (True, True)
    assert "failed" in line


def test_the_parser_seeds_are_files_of_the_tree() -> None:
    for seed in description_trigger.PARSER_SEEDS:
        assert (ROOT / seed).is_file(), seed


def test_the_override_names_itself_even_without_a_main_branch(tmp_path: Path) -> None:
    _git(tmp_path, "init", "-q", "-b", "trunk")
    (tmp_path / "a").write_text("a\n")
    _git(tmp_path, "add", ".")
    _git(tmp_path, "commit", "-q", "-m", "base")
    assert plan(tmp_path, override=True)[1] == "check: descriptions run - --descriptions given"


def test_a_failing_diff_names_the_failure_and_runs_everything(
    repo: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    def failing(root: Path) -> description_trigger.Changes:
        raise description_trigger.DiffError("git diff failed")

    monkeypatch.setattr(description_trigger, "changes", failing)
    decision, line = plan(repo, override=False)
    assert (decision.pure, decision.parser) == (True, True)
    assert line == "check: descriptions run - git diff failed"


def test_the_trigger_line_prints_under_asan_and_ignores_nothing(
    monkeypatch: pytest.MonkeyPatch, capsys: pytest.CaptureFixture[str]
) -> None:
    commands: list[list[str]] = []

    class Done:
        returncode = 0
        stdout = ""

    def fake_run(command: list[str], **_: object) -> Done:
        commands.append(command)
        return Done()

    def no_changes(root: Path) -> description_trigger.Changes:
        return description_trigger.Changes((), "b" * 40, 0)

    monkeypatch.setattr(check.subprocess, "run", fake_run)
    monkeypatch.setattr(description_trigger, "changes", no_changes)
    check.run(True)
    assert "check: descriptions skipped" in capsys.readouterr().out
    assert not any(arg.startswith("--ignore=") for command in commands for arg in command)


def test_the_check_command_passes_its_flags_to_the_gate(monkeypatch: pytest.MonkeyPatch) -> None:
    calls: list[tuple[bool, int | None, bool, bool]] = []

    def fake_run(
        asan: bool, jobs: int | None = None, fail_fast: bool = False, descriptions: bool = False
    ) -> int:
        calls.append((asan, jobs, fail_fast, descriptions))
        return 0

    monkeypatch.setattr(check, "run", fake_run)
    runner = CliRunner()
    declared = check.command()
    assert runner.invoke(declared, ["--descriptions", "-j", "3"]).exit_code == 0
    assert runner.invoke(declared, ["--asan", "--fail-fast"]).exit_code == 0
    assert calls == [(False, 3, False, True), (True, None, True, False)]
