"""Which description tests the gate's pytest stage runs.

The tests of `tests/python/description` run when the branch touched their inputs or when
`uv run pcons run check --descriptions` asks for them. Three sets:

- `ALWAYS_RUN` boots a Machine or reads model rows, so a change outside the description inputs can
  break it. It always runs, as do the tests of `tests/python/stm32`.
- The parser set only loads shipped data through the native parser. It runs on a description input
  change or a change of the native description parser and the headers it includes.
- The pure set is every other test file of the directory. It runs on a description input change.
"""

from __future__ import annotations

import re
import subprocess
from collections.abc import Iterable
from dataclasses import dataclass
from pathlib import Path
from typing import Final

DESCRIPTION_TESTS: Final = "tests/python/description"

DESCRIPTION_INPUTS: Final = (
    "python/popcorn/stm32/",
    "tests/python/description/",
    "tests/data/stm32/",
    "tests/data/desc/",
    "data/schema/part_description.schema.json",
    "popcorn_build/cmsis_dirs.py",
    "popcorn_build/part_sweep.py",
    "deps.toml",
    "popcorn_build/check.py",
    "popcorn_build/description_trigger.py",
    "tests/build_memo.py",
    "tests/conftest.py",
    "python/popcorn/_errors.py",
)
"""Paths whose change runs every description test. A name ending in `/` is a directory."""

PARSER_SEEDS: Final = (
    "native/src/core/description.cpp",
    "native/include/popcorn/core/description.hpp",
    "native/src/bind/description.cpp",
    "native/src/bind/description.hpp",
    "python/popcorn/_part_description.py",
)
"""Sources of the native description parser. A change of one of them, or of a header they include
under `native/`, runs the parser set."""

ALWAYS_RUN: Final = frozenset(
    f"{DESCRIPTION_TESTS}/{name}"
    for name in (
        "shipped/test_description_core_cpuid.py",
        "shipped/test_description_core_m3.py",
        "shipped/test_description_core_m4.py",
        "description_build/test_description_build_h573.py",
        "description_build/test_description_die_identity.py",
        "description_build/test_description_l1_attach.py",
        "description_build/test_description_l4_attach.py",
        "description_build/test_description_l4_family.py",
    )
)
"""Test files that boot a Machine or read model rows."""

PARSER_TESTS: Final = frozenset(
    f"{DESCRIPTION_TESTS}/{name}"
    for name in (
        "shipped/test_description_shipped.py",
        "description_build/test_description_otg_fs_csrst.py",
        "description_build/test_description_subfamily_versions.py",
        "description_build/test_description_tim15_trigger.py",
    )
)
"""Test files that load shipped data through the native parser, besides the `fresh_*` ones."""
PARSER_TEST_GLOB: Final = "fresh_*/test_description_fresh_*.py"


@dataclass(frozen=True, slots=True)
class Decision:
    """Which description sets run, and why."""

    pure: bool
    parser: bool
    reason: str


@dataclass(frozen=True, slots=True)
class Changes:
    """The files that differ from the merge base with main."""

    paths: tuple[str, ...]
    base: str
    uncommitted: int


def _matches(path: str, names: Iterable[str]) -> bool:
    return any(path.startswith(name) if name.endswith("/") else path == name for name in names)


def decide(
    paths: Iterable[str], override: bool, parser_paths: Iterable[str] = PARSER_SEEDS
) -> Decision:
    """The sets to run for the changed @p paths, all of them with @p override. @p parser_paths
    are the files whose change runs the parser set."""
    if override:
        return Decision(True, True, "--descriptions given")
    changed = list(paths)
    inputs = [path for path in changed if _matches(path, DESCRIPTION_INPUTS)]
    if inputs:
        return Decision(True, True, f"{len(inputs)} description input(s) changed")
    names = list(parser_paths)
    parser = [path for path in changed if _matches(path, names)]
    if parser:
        return Decision(False, True, f"{len(parser)} native description parser file(s) changed")
    return Decision(False, False, "no description input changed")


_INCLUDE: Final = re.compile(r'^\s*#\s*include\s*[<"]([^>"]+)[>"]', re.MULTILINE)


def parser_inputs(root: Path) -> tuple[str, ...]:
    """The sources of the native description parser and every header under `native/` they
    include, directly or not, as paths relative to @p root."""
    search = [root / "native" / "include", root / "native" / "src"]
    found: set[str] = set(PARSER_SEEDS)
    pending = [name for name in PARSER_SEEDS if name.startswith("native/")]
    while pending:
        current = root / pending.pop()
        try:
            text = current.read_text(encoding="utf-8")
        except OSError:
            continue
        for name in _INCLUDE.findall(text):
            for base in (current.parent, *search):
                header = base / name
                if header.is_file():
                    relative = header.resolve().relative_to(root.resolve()).as_posix()
                    if relative not in found:
                        found.add(relative)
                        pending.append(relative)
                    break
    return tuple(sorted(found))


class DiffError(Exception):
    """A git command of `changes` failed."""


def _git(root: Path, *args: str) -> list[str] | None:
    done = subprocess.run(["git", *args], cwd=root, capture_output=True, text=True, check=False)
    if done.returncode != 0:
        return None
    return done.stdout.split("\0") if "-z" in args else done.stdout.split()


def _paths(root: Path, *args: str) -> list[str]:
    found = _git(root, *args, "-z")
    if found is None:
        raise DiffError(f"git {' '.join(args)} failed")
    return [path for path in found if path]


def changes(root: Path) -> Changes | None:
    """The files changed since the merge base of HEAD and main, else origin/main, uncommitted
    ones and untracked ones included. Renames count as a deletion and an addition. None without
    a main branch to diff against.

    @throws DiffError when a git command fails after the base was found
    """
    base: str | None = None
    for ref in ("main", "origin/main"):
        found = _git(root, "merge-base", "HEAD", ref)
        if found:
            base = found[0]
            break
    if base is None:
        return None
    committed = _paths(root, "diff", "--name-only", "--no-renames", base, "HEAD")
    tracked = _paths(root, "diff", "--name-only", "--no-renames", "HEAD")
    untracked = _paths(root, "ls-files", "--others", "--exclude-standard")
    uncommitted = set(tracked) | set(untracked)
    return Changes(tuple(sorted(set(committed) | uncommitted)), base, len(uncommitted))


def describe(decision: Decision, found: Changes | None) -> str:
    """The line the gate prints before its stages."""
    if decision.pure:
        verdict = "run"
    elif decision.parser:
        verdict = "parser tests only"
    else:
        verdict = "skipped"
    if found is None:
        return f"check: descriptions {verdict} - {decision.reason}"
    return (
        f"check: descriptions {verdict} - {decision.reason}, base {found.base[:12]}, "
        f"{len(found.paths)} file(s) changed, {found.uncommitted} uncommitted"
    )


def plan(root: Path, override: bool) -> tuple[Decision, str]:
    """The decision of the gate in @p root and the line that tells it. Without a main branch to
    diff against, or when the diff fails, every description test runs."""
    failure: str | None = None
    try:
        found = changes(root)
    except DiffError as exc:
        found = None
        failure = str(exc)
    if found is None:
        reason = "--descriptions given" if override else failure or "no main branch to diff against"
        decision = Decision(True, True, reason)
    else:
        decision = decide(found.paths, override, parser_inputs(root))
    return decision, describe(decision, found)


def ignored_tests(root: Path, decision: Decision) -> list[str]:
    """`--ignore` arguments for the description test files @p decision leaves out."""
    parser_tests = set(PARSER_TESTS)
    for path in sorted((root / DESCRIPTION_TESTS).glob(PARSER_TEST_GLOB)):
        parser_tests.add(path.relative_to(root).as_posix())
    ignored: list[str] = []
    for path in sorted((root / DESCRIPTION_TESTS).rglob("test_*.py")):
        name = path.relative_to(root).as_posix()
        if name in ALWAYS_RUN:
            continue
        if name in parser_tests:
            if not decision.parser:
                ignored.append(f"--ignore={name}")
        elif not decision.pure:
            ignored.append(f"--ignore={name}")
    return ignored
