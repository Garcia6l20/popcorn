"""Register the load-aware timeout timer and turn a pytest-timeout kill of an xdist worker into a
timeout failure naming the test.

The report holds `faulthandler`'s dump of every thread, which builds no frame object, so it cannot
keep a running test's locals alive.

Also schedule `-n` runs with xdist `worksteal` unless a `--dist` or `-d` comes from the command
line, `PYTEST_ADDOPTS` or the ini file.

Also memoise the description builder, see `build_memo`.
"""

import faulthandler
import functools
import hashlib
import shutil
import tempfile
from collections.abc import Iterator
from pathlib import Path
from typing import Any

import build_memo
import pytest

from popcorn_build import load_timeout

build_memo.install()

_DIR_KEY = "popcorn_timeout_dir"
_controller_dir: Path | None = None


def _report_path(directory: Path, nodeid: str) -> Path:
    return directory / hashlib.sha256(nodeid.encode()).hexdigest()


def _report(directory: Path, item: pytest.Item, settings: Any, extension: float) -> None:
    waited = f" plus {extension:.1f} s of run-queue wait" if extension > 0 else ""
    with _report_path(directory, item.nodeid).open("w") as report:
        report.write(
            f"Timeout: {item.nodeid} ran past {settings.timeout:g} s{waited}, pytest-timeout killed"
            " the worker\n\n"
        )
        report.flush()
        faulthandler.dump_traceback(file=report, all_threads=True)


@pytest.hookimpl(tryfirst=True)
def pytest_cmdline_main(config: pytest.Config) -> None:
    option = config.option
    if (
        getattr(option, "numprocesses", None)
        and getattr(option, "dist", None) == "no"
        and not getattr(option, "distload", False)
    ):
        option.dist = "worksteal"


def pytest_unconfigure() -> None:
    if _controller_dir is not None:
        shutil.rmtree(_controller_dir, ignore_errors=True)


def pytest_configure(config: pytest.Config) -> None:
    config.addinivalue_line(
        "markers", "no_build_memo: build every description in the test through the builder itself"
    )
    if not config.pluginmanager.is_registered(load_timeout):
        config.pluginmanager.register(load_timeout, "popcorn-load-timeout")
    workerinput = getattr(config, "workerinput", None)
    if workerinput is not None and _DIR_KEY in workerinput:
        directory = Path(workerinput[_DIR_KEY])
        build_memo.install().share(directory / "builds")
        load_timeout.on_kill = functools.partial(_report, directory)


@pytest.fixture(scope="session")
def run_directory(request: pytest.FixtureRequest, tmp_path_factory: pytest.TempPathFactory) -> Path:
    """A directory every worker of this run shares, private to the run. Under xdist it is removed
    with the run, without xdist it is the run's base temporary directory, which pytest keeps for
    its last runs."""
    workerinput = getattr(request.config, "workerinput", None)
    if workerinput is not None and _DIR_KEY in workerinput:
        return Path(workerinput[_DIR_KEY])
    return tmp_path_factory.getbasetemp()


@pytest.hookimpl(optionalhook=True)
def pytest_configure_node(node: Any) -> None:
    global _controller_dir
    if _controller_dir is None:
        _controller_dir = Path(tempfile.mkdtemp(prefix="popcorn-timeouts-"))
    node.workerinput[_DIR_KEY] = str(_controller_dir)


@pytest.hookimpl(optionalhook=True)
def pytest_handlecrashitem(crashitem: str, report: pytest.TestReport) -> None:
    if _controller_dir is None:
        return
    path = _report_path(_controller_dir, crashitem)
    if path.exists():
        report.longrepr = path.read_text()


@pytest.fixture(autouse=True)
def _unmemoised_build(request: pytest.FixtureRequest) -> Iterator[None]:
    if "no_build_memo" not in request.keywords:
        yield
        return
    with build_memo.install().bypassed():
        yield
