"""The load-aware timeout timer: the credit rules on an injected clock, then real runs of pytest
over threads starved by pinned busy loops.

The directory is outside the gate's pytest stage and runs when named:
`python -m pytest tests/harness`.
"""

from __future__ import annotations

import contextlib
import fcntl
import gc
import importlib
import os
import signal
import subprocess
import sys
import tempfile
import textwrap
import threading
import time
import traceback
import types
import weakref
from collections.abc import Callable, Generator
from dataclasses import dataclass
from pathlib import Path
from typing import Any, cast, override

import pytest

from popcorn_build import load_timeout
from popcorn_build.load_timeout import Deadline, RunQueue, Verdict

PID = 100
ROOT = Path(__file__).resolve().parents[2]
BASE = 10.0
SECOND = 1_000_000_000


class Clock:
    def __init__(self, step: float = 0.0) -> None:
        self.now = 0.0
        self.step = step

    def __call__(self) -> float:
        self.now += self.step
        return self.now


class Reader:
    def __init__(self) -> None:
        self.waits: dict[tuple[int, int], int] = {}

    def __call__(self) -> dict[tuple[int, int], int]:
        return dict(self.waits)


@dataclass
class Rig:
    clock: Clock
    reader: Reader
    queue: RunQueue
    deadline: Deadline

    def wait(self, tid: int, seconds: float, pid: int = PID) -> None:
        key = (pid, tid)
        self.reader.waits[key] = self.reader.waits.get(key, 0) + round(seconds * SECOND)
        self.queue.sample()

    def advance_to_deadline(self) -> None:
        self.clock.now = self.deadline.at


def rig(base: float = BASE, initial: dict[int, int] | None = None, step: float = 0.0) -> Rig:
    clock = Clock(step)
    reader = Reader()
    reader.waits = {(PID, tid): value for tid, value in (initial or {}).items()}
    queue = RunQueue(reader)
    return Rig(clock, reader, queue, Deadline(base, clock, queue))


def test_a_test_with_no_run_queue_wait_is_killed_at_its_plain_timeout() -> None:
    r = rig()
    r.advance_to_deadline()
    assert r.deadline.extend() is None
    assert r.deadline.at == BASE


@pytest.mark.parametrize(
    ("base", "waited", "extended"),
    [
        (10.0, 0.09, False),
        (10.0, 0.11, True),
        (1.0, 0.04, False),
        (1.0, 0.06, True),
    ],
)
def test_wait_below_the_larger_of_50_ms_and_one_percent_of_the_timeout_is_a_kill(
    base: float, waited: float, extended: bool
) -> None:
    r = rig(base)
    r.wait(1, waited)
    r.advance_to_deadline()
    moved = r.deadline.extend()
    assert (moved is not None) is extended
    if moved is not None:
        assert moved == pytest.approx(waited)


def test_the_wait_of_a_thread_that_exited_stays_in_the_sum() -> None:
    r = rig()
    r.wait(2, 4.0)
    del r.reader.waits[PID, 2]
    r.queue.sample()
    r.advance_to_deadline()
    assert r.queue.wait() == pytest.approx(4.0)
    assert r.deadline.extend() == pytest.approx(4.0)


def test_a_reused_tid_counts_the_old_and_the_new_thread_once_each() -> None:
    r = rig(initial={5: 2 * SECOND})
    r.reader.waits[PID, 5] = 5 * SECOND
    r.queue.sample()
    assert r.queue.wait() == pytest.approx(3.0)
    r.reader.waits[PID, 5] = 1 * SECOND
    r.queue.sample()
    assert r.queue.wait() == pytest.approx(4.0)
    r.reader.waits[PID, 5] = 3 * SECOND
    r.queue.sample()
    assert r.queue.wait() == pytest.approx(6.0)


def test_a_thread_started_after_arming_counts_from_zero() -> None:
    r = rig(initial={1: 7 * SECOND})
    r.reader.waits[PID, 9] = 2 * SECOND
    r.queue.sample()
    assert r.queue.wait() == pytest.approx(2.0)


def test_a_child_and_a_grandchild_count_like_threads() -> None:
    r = rig()
    r.wait(1, 2.0, pid=200)
    r.wait(1, 3.0, pid=300)
    assert r.queue.wait() == pytest.approx(5.0)


def test_a_child_that_exited_keeps_the_wait_it_earned() -> None:
    r = rig()
    r.wait(1, 4.0, pid=200)
    del r.reader.waits[200, 1]
    r.queue.sample()
    assert r.queue.wait() == pytest.approx(4.0)


def test_a_reused_pid_counts_both_children() -> None:
    r = rig()
    r.wait(1, 3.0, pid=200)
    r.reader.waits[200, 1] = 1 * SECOND
    r.queue.sample()
    assert r.queue.wait() == pytest.approx(4.0)


def test_many_children_credit_at_most_the_wall_time_of_the_round() -> None:
    r = rig()
    for pid in range(200, 220):
        r.wait(1, BASE, pid=pid)
    r.advance_to_deadline()
    assert r.deadline.extend() == pytest.approx(BASE)


def test_the_sampler_thread_is_left_out_of_the_sum() -> None:
    r = rig()
    r.reader.waits[PID, 77] = 50 * SECOND
    r.queue.sample(skip=(PID, 77))
    assert r.queue.wait() == 0.0


def test_parallel_threads_credit_at_most_the_wall_time_of_the_round() -> None:
    r = rig()
    for tid in range(8):
        r.wait(tid, BASE)
    r.advance_to_deadline()
    assert r.deadline.extend() == pytest.approx(BASE)
    assert r.deadline.at == pytest.approx(2 * BASE)


def test_constant_starvation_extends_up_to_four_times_the_timeout_and_no_further() -> None:
    r = rig()
    ends: list[float] = []
    while True:
        r.wait(1, r.deadline.at - r.clock.now if ends else BASE)
        r.advance_to_deadline()
        if r.deadline.extend() is None:
            break
        ends.append(r.deadline.at)
        assert len(ends) < 10
    assert ends == pytest.approx([2 * BASE, 3 * BASE, 4 * BASE])
    assert r.deadline.at == 4 * BASE
    assert r.deadline.extension == pytest.approx(3 * BASE)


def test_half_starvation_extends_by_about_one_timeout_in_total() -> None:
    r = rig()
    rounds = 0
    first = True
    while True:
        wall = BASE if first else r.deadline.at - r.clock.now
        first = False
        r.wait(1, wall / 2)
        r.advance_to_deadline()
        if r.deadline.extend() is None:
            break
        rounds += 1
        assert rounds < 50
    assert 0.9 * BASE < r.deadline.extension <= BASE


def test_the_wait_of_a_round_is_credited_once() -> None:
    r = rig()
    r.wait(1, 4.0)
    r.advance_to_deadline()
    assert r.deadline.extend() == pytest.approx(4.0)
    r.advance_to_deadline()
    assert r.deadline.extend() is None


def test_a_debugger_leaves_the_deadline_alone() -> None:
    r = rig()
    r.wait(1, 4.0)
    r.advance_to_deadline()
    assert r.deadline.settle(debugging=True) is Verdict.ABANDONED
    assert r.deadline.at == BASE
    assert r.deadline.extension == 0.0
    assert r.deadline.settle(debugging=False) is Verdict.EXTENDED


def test_the_watch_ends_without_a_kill_under_a_debugger() -> None:
    r = rig(step=5.0)
    r.clock.now = 2 * BASE
    fired: list[float] = []
    load_timeout.watch(
        r.deadline, r.queue, threading.Event(), lambda: True, fired.append, threading.Lock()
    )
    assert fired == []


def test_the_watch_kills_a_test_with_no_wait_and_leaves_out_its_own_thread() -> None:
    r = rig(step=5.0)
    r.clock.now = 2 * BASE
    r.reader.waits[os.getpid(), threading.get_native_id()] = 99 * SECOND
    fired: list[float] = []
    load_timeout.watch(
        r.deadline, r.queue, threading.Event(), lambda: False, fired.append, threading.Lock()
    )
    assert fired == [0.0]


def test_a_cancel_that_wins_the_race_against_the_deadline_is_never_killed() -> None:
    r = rig(step=5.0)
    r.clock.now = 2 * BASE
    stop = threading.Event()
    fired: list[float] = []

    def cancel_while_sampling(skip: int | None = None) -> None:
        stop.set()

    r.queue.sample = cancel_while_sampling  # pyright: ignore[reportAttributeAccessIssue]
    load_timeout.watch(r.deadline, r.queue, stop, lambda: False, fired.append, threading.Lock())
    assert fired == []


class RecordingEvent(threading.Event):
    def __init__(self) -> None:
        super().__init__()
        self.timeouts: list[float | None] = []

    @override
    def wait(self, timeout: float | None = None) -> bool:
        self.timeouts.append(timeout)
        return False


def test_an_error_while_sampling_waits_for_the_cap_and_then_kills() -> None:
    r = rig()
    r.clock.now = 10.0
    stop = RecordingEvent()
    fired: list[float] = []

    def broken(skip: tuple[int, int] | None = None) -> None:
        raise RuntimeError

    r.queue.sample = broken  # pyright: ignore[reportAttributeAccessIssue]
    load_timeout.watch(r.deadline, r.queue, stop, lambda: False, fired.append, threading.Lock())
    assert stop.timeouts[-1] == pytest.approx(r.deadline.start + 4 * BASE - 10.0)
    assert fired == [0.0]


def test_a_cancel_waits_for_a_kill_that_took_the_lock() -> None:
    r = rig(step=5.0)
    r.clock.now = 2 * BASE
    stop = threading.Event()
    lock = threading.Lock()
    inside = threading.Event()
    release = threading.Event()

    def blocked(extension: float) -> None:
        inside.set()
        release.wait(10)

    watcher = threading.Thread(
        target=load_timeout.watch,
        args=(r.deadline, r.queue, stop, lambda: False, blocked, lock),
    )
    canceller = threading.Thread(target=load_timeout.stop_watch, args=(stop, lock))
    watcher.start()
    try:
        assert inside.wait(10)
        canceller.start()
        canceller.join(0.3)
        assert canceller.is_alive()
        assert not stop.is_set()
    finally:
        release.set()
    canceller.join(10)
    watcher.join(10)
    assert stop.is_set()


class FakeItem:
    nodeid = "pkg/test_x.py::test_x"
    cancel_timeout: Callable[[], None] | None = None
    config: FakeConfig


@dataclass
class Settings:
    timeout: float = BASE
    method: str = "thread"
    disable_debugger_detection: bool = False


def samplers() -> list[threading.Thread]:
    return [thread for thread in threading.enumerate() if thread.name == load_timeout.SAMPLER_NAME]


def test_unreadable_schedstat_leaves_the_timer_to_pytest_timeout(
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    monkeypatch.setattr(load_timeout, "read_schedstat", lambda: None)
    before = len(samplers())
    item = FakeItem()
    assert load_timeout.pytest_timeout_set_timer(cast(pytest.Item, item), Settings()) is None
    assert len(samplers()) == before
    assert item.cancel_timeout is None


def test_the_timer_runs_one_named_thread_and_cancels_it() -> None:
    item = FakeItem()
    before = len(samplers())
    assert load_timeout.pytest_timeout_set_timer(cast(pytest.Item, item), Settings()) is True
    assert item.cancel_timeout is not None
    try:
        assert len(samplers()) == before + 1
    finally:
        item.cancel_timeout()
    assert len(samplers()) == before


def test_the_sampler_thread_makes_python_calls_under_its_fixed_name(
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    monkeypatch.setattr(load_timeout, "SAMPLE_INTERVAL", 0.001)
    seen: set[str] = set()

    def profile(frame: types.FrameType, event: str, arg: object) -> None:
        if event == "call":
            seen.add(threading.current_thread().name)

    item = FakeItem()
    threading.setprofile_all_threads(profile)
    try:
        assert load_timeout.pytest_timeout_set_timer(cast(pytest.Item, item), Settings()) is True
        time.sleep(0.2)
    finally:
        threading.setprofile_all_threads(None)
        assert item.cancel_timeout is not None
        item.cancel_timeout()
    assert load_timeout.SAMPLER_NAME in seen


def test_a_sampler_that_runs_every_millisecond_stays_out_of_the_profile_assertions(
    tmp_path: Path,
) -> None:
    (tmp_path / "fastsampler.py").write_text(
        "import popcorn_build.load_timeout as lt\nlt.SAMPLE_INTERVAL = 0.001\n"
    )
    env = {
        key: value for key, value in os.environ.items() if not key.startswith(("PYTEST_", "COV_"))
    }
    env["PYTHONPATH"] = os.pathsep.join([str(tmp_path), str(ROOT)])
    args = [sys.executable, "-m", "pytest", "-q", "-p", "no:cacheprovider", "-p", "fastsampler"]
    args.append("tests/python/api/test_crossings.py")
    done = subprocess.run(
        args, cwd=ROOT, env=env, capture_output=True, text=True, timeout=100, check=False
    )
    assert done.returncode == 0, done.stdout[-3000:]
    assert " passed" in done.stdout


class Probe:
    pass


def test_building_the_kill_report_leaves_the_frames_of_the_test_collectable(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    repo_conftest = importlib.import_module("conftest")
    started = threading.Event()
    release = threading.Event()
    real_format_stack = traceback.format_stack

    def blocking(*args: Any, **kwargs: Any) -> list[str]:
        started.set()
        release.wait(10)
        return real_format_stack(*args, **kwargs)

    monkeypatch.setattr(traceback, "format_stack", blocking)
    reporter = threading.Thread(
        target=repo_conftest._report,  # pyright: ignore[reportPrivateUsage]
        args=(tmp_path, FakeItem(), Settings(), 0.0),
    )

    def holder() -> weakref.ReferenceType[Probe]:
        probe = Probe()
        reporter.start()
        started.wait(0.5)
        return weakref.ref(probe)

    ref = holder()
    gc.collect()
    try:
        assert ref() is None
    finally:
        release.set()
        reporter.join(10)
    report = next(tmp_path.iterdir()).read_text()
    assert report.startswith(f"Timeout: {FakeItem.nodeid} ran past 10 s, pytest-timeout killed")
    assert "Thread" in report


class Recorder:
    def __init__(self) -> None:
        self.calls: list[tuple[object, object]] = []
        self.called = threading.Event()

    def __call__(self, item: object, settings: object) -> None:
        self.calls.append((item, settings))
        self.called.set()


def new_sampler(before: list[threading.Thread]) -> threading.Thread | None:
    return next((thread for thread in samplers() if thread not in before), None)


@pytest.mark.parametrize(("detection_off", "kills"), [(False, 0), (True, 1)])
def test_a_debugger_spares_the_test_unless_the_detection_is_disabled(
    monkeypatch: pytest.MonkeyPatch, detection_off: bool, kills: int
) -> None:
    recorder = Recorder()
    monkeypatch.setattr(load_timeout, "is_debugging", lambda: True)
    monkeypatch.setattr(load_timeout, "timeout_timer", recorder)
    monkeypatch.setattr(load_timeout, "on_kill", None)
    item = FakeItem()
    settings = Settings(timeout=0.1, disable_debugger_detection=detection_off)
    before = samplers()
    assert load_timeout.pytest_timeout_set_timer(cast(pytest.Item, item), settings) is True
    assert item.cancel_timeout is not None
    try:
        thread = new_sampler(before)
        assert thread is not None
        thread.join(timeout=10)
        assert not thread.is_alive()
    finally:
        item.cancel_timeout()
    assert len(recorder.calls) == kills


def test_a_signal_method_off_the_main_thread_falls_back_to_the_thread_method() -> None:
    before = signal.getsignal(signal.SIGALRM)
    item = FakeItem()
    outcome: list[bool | None] = []

    def arm() -> None:
        settings = Settings(method="signal")
        outcome.append(load_timeout.pytest_timeout_set_timer(cast(pytest.Item, item), settings))
        assert item.cancel_timeout is not None
        item.cancel_timeout()

    worker = threading.Thread(target=arm)
    worker.start()
    worker.join()
    assert outcome == [True]
    assert signal.getsignal(signal.SIGALRM) is before


def test_cancelling_the_signal_method_restores_the_default_handler() -> None:
    if threading.current_thread() is not threading.main_thread():
        pytest.skip("the signal method arms only from the main thread")
    before = signal.getsignal(signal.SIGALRM)
    item = FakeItem()
    try:
        settings = Settings(method="signal")
        assert load_timeout.pytest_timeout_set_timer(cast(pytest.Item, item), settings) is True
        assert signal.getsignal(signal.SIGALRM) not in (signal.SIG_DFL, before)
        assert item.cancel_timeout is not None
        item.cancel_timeout()
        assert signal.getsignal(signal.SIGALRM) is signal.SIG_DFL
    finally:
        signal.signal(signal.SIGALRM, before)


@pytest.mark.filterwarnings("ignore::pytest.PytestUnhandledThreadExceptionWarning")
def test_a_failing_report_still_ends_in_the_kill(monkeypatch: pytest.MonkeyPatch) -> None:
    recorder = Recorder()

    def failing(item: object, settings: object, extension: float) -> None:
        raise OSError

    monkeypatch.setattr(load_timeout, "timeout_timer", recorder)
    monkeypatch.setattr(load_timeout, "on_kill", failing)
    item = FakeItem()
    settings = Settings(timeout=0.1, disable_debugger_detection=True)
    assert load_timeout.pytest_timeout_set_timer(cast(pytest.Item, item), settings) is True
    assert item.cancel_timeout is not None
    try:
        assert recorder.called.wait(10)
    finally:
        item.cancel_timeout()


@pytest.mark.filterwarnings("ignore::pytest.PytestUnhandledThreadExceptionWarning")
def test_a_failing_note_still_sends_the_signal(monkeypatch: pytest.MonkeyPatch) -> None:
    if threading.current_thread() is not threading.main_thread():
        pytest.skip("the signal method arms only from the main thread")
    recorder = Recorder()

    def failing(item: object, extension: float) -> None:
        raise OSError

    monkeypatch.setattr(load_timeout, "timeout_sigalrm", recorder)
    monkeypatch.setattr(load_timeout, "_note", failing)
    before = signal.getsignal(signal.SIGALRM)
    item = FakeItem()
    settings = Settings(timeout=0.1, method="signal", disable_debugger_detection=True)
    try:
        assert load_timeout.pytest_timeout_set_timer(cast(pytest.Item, item), settings) is True
        assert item.cancel_timeout is not None
        assert recorder.called.wait(10)
        item.cancel_timeout()
    finally:
        signal.signal(signal.SIGALRM, before)


class FakeWriter:
    def __init__(self) -> None:
        self.lines: list[str] = []

    def line(self, text: str) -> None:
        self.lines.append(text)


class FakeConfig:
    def __init__(self) -> None:
        self.writer = FakeWriter()

    def get_terminal_writer(self) -> FakeWriter:
        return self.writer


def test_the_note_names_the_test_and_the_extension_only_when_there_is_one() -> None:
    item = FakeItem()
    item.config = FakeConfig()
    load_timeout._note(cast(pytest.Item, item), 0.0)  # pyright: ignore[reportPrivateUsage]
    assert item.config.writer.lines == []
    load_timeout._note(cast(pytest.Item, item), 2.46)  # pyright: ignore[reportPrivateUsage]
    assert item.config.writer.lines == [
        f"popcorn: extended {item.nodeid} by 2.5 s of run-queue wait"
    ]


def test_the_repo_session_registers_the_timer(pytestconfig: pytest.Config) -> None:
    assert pytestconfig.pluginmanager.has_plugin("popcorn-load-timeout")


@pytest.mark.skipif(sys.platform != "linux", reason="needs /proc/<pid>/task/<tid>/schedstat")
def test_the_schedstat_reader_lists_this_thread() -> None:
    waits = load_timeout.read_schedstat()
    assert waits is not None
    assert (os.getpid(), threading.get_native_id()) in waits


@pytest.mark.skipif(sys.platform != "linux", reason="needs /proc/<pid>/task/<tid>/children")
def test_the_schedstat_reader_lists_twenty_children_and_a_grandchild() -> None:
    nested = (
        "import subprocess, sys\n"
        "print(subprocess.Popen(['sleep', '30']).pid, flush=True)\n"
        "sys.stdin.read()"
    )
    children = [subprocess.Popen(["sleep", "30"]) for _ in range(19)]
    nest = subprocess.Popen(
        [sys.executable, "-c", nested], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True
    )
    grandchild = 0
    try:
        assert nest.stdout is not None
        grandchild = int(nest.stdout.readline())
        wanted = {child.pid for child in children} | {nest.pid, grandchild}
        deadline = time.monotonic() + 10
        pids: set[int] = set()
        while time.monotonic() < deadline:
            waits = load_timeout.read_schedstat()
            assert waits is not None
            pids = {pid for pid, _ in waits}
            if wanted <= pids:
                break
            time.sleep(0.05)
        assert wanted <= pids
    finally:
        for child in children:
            child.kill()
        nest.kill()
        if grandchild:
            with contextlib.suppress(ProcessLookupError):
                os.kill(grandchild, signal.SIGKILL)
        for child in children:
            child.wait()
        nest.wait()


def _vanishing(monkeypatch: pytest.MonkeyPatch, outcomes: dict[str, BaseException | str]) -> None:
    real_read = load_timeout._read_file  # pyright: ignore[reportPrivateUsage]

    def fake(path: str) -> bytes:
        outcome = outcomes.get(path)
        if isinstance(outcome, BaseException):
            raise outcome
        if outcome is not None:
            return outcome.encode()
        return real_read(path)

    monkeypatch.setattr(load_timeout, "_read_file", fake)


@pytest.fixture
def second_thread() -> Generator[threading.Thread]:
    release = threading.Event()
    thread = threading.Thread(target=release.wait)
    thread.start()
    try:
        yield thread
    finally:
        release.set()
        thread.join()


@pytest.mark.skipif(sys.platform != "linux", reason="needs /proc/<pid>/task/<tid>/schedstat")
@pytest.mark.parametrize("error", [FileNotFoundError, ProcessLookupError])
def test_a_thread_that_exits_during_the_read_is_left_out_not_fatal(
    monkeypatch: pytest.MonkeyPatch, second_thread: threading.Thread, error: type[OSError]
) -> None:
    pid = os.getpid()
    gone = f"/proc/{pid}/task/{second_thread.native_id}/schedstat"
    with monkeypatch.context() as patch:
        _vanishing(patch, {gone: error()})
        waits = load_timeout.read_schedstat()
    assert waits is not None
    assert (pid, threading.get_native_id()) in waits
    assert (pid, second_thread.native_id) not in waits


@pytest.mark.skipif(sys.platform != "linux", reason="needs /proc/<pid>/task/<tid>/schedstat")
def test_a_child_that_exits_during_the_read_is_left_out_not_fatal(
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    child = subprocess.Popen(["sleep", "20"])
    try:
        deadline = time.monotonic() + 10
        while time.monotonic() < deadline:
            seen = load_timeout.read_schedstat()
            if seen is not None and child.pid in {pid for pid, _ in seen}:
                break
            time.sleep(0.05)
        gone = f"/proc/{child.pid}/task/{child.pid}/schedstat"
        with monkeypatch.context() as patch:
            _vanishing(patch, {gone: FileNotFoundError()})
            waits = load_timeout.read_schedstat()
        assert waits is not None
        assert child.pid not in {pid for pid, _ in waits}
    finally:
        child.kill()
        child.wait()


@pytest.mark.skipif(sys.platform != "linux", reason="needs /proc/<pid>/task/<tid>/children")
def test_an_unparsable_children_file_is_left_out_not_fatal(monkeypatch: pytest.MonkeyPatch) -> None:
    pid = os.getpid()
    broken = f"/proc/{pid}/task/{threading.get_native_id()}/children"
    with monkeypatch.context() as patch:
        _vanishing(patch, {broken: "x 7"})
        waits = load_timeout.read_schedstat()
    assert waits is not None
    assert (pid, threading.get_native_id()) in waits


@pytest.mark.skipif(sys.platform != "linux", reason="needs /proc/<pid>/task/<tid>/schedstat")
def test_an_unparsable_file_of_this_process_declines_the_timer(
    monkeypatch: pytest.MonkeyPatch, second_thread: threading.Thread
) -> None:
    broken = f"/proc/{os.getpid()}/task/{second_thread.native_id}/schedstat"
    with monkeypatch.context() as patch:
        _vanishing(patch, {broken: "garbage"})
        assert load_timeout.read_schedstat() is None


HOG = textwrap.dedent("""
    import os, time
    os.sched_setaffinity(0, {@CPU@})
    open("@READY@", "w").close()
    end = time.monotonic() + @SECONDS@
    while time.monotonic() < end:
        pass
    """)

HEADER = textwrap.dedent("""
    import os, subprocess, sys, threading, time
    import pytest

    EVERYWHERE = os.sched_getaffinity(0)

    def begin(pin=True):
        with open("start", "w") as stream:
            stream.write(repr(time.monotonic()))
        os.sched_setaffinity(0, {@CPU@} if pin else EVERYWHERE)

    def burn(seconds):
        started = time.thread_time()
        while time.thread_time() - started < seconds:
            pass

    def occupy(seconds):
        os.sched_setaffinity(0, {@CPU@})
        until = time.monotonic() + seconds
        while time.monotonic() < until:
            pass

    def spin():
        while True:
            pass

    CHILD = "\\n".join([
        "import os, time",
        "os.sched_setaffinity(0, {@CPU@})",
        "started = time.thread_time()",
        "while time.thread_time() - started < %r: pass",
    ])

    def child(seconds):
        subprocess.run([sys.executable, "-c", CHILD % seconds], check=True)
    """)

MARK_KILL = textwrap.dedent("""
    import popcorn_build.load_timeout as lt

    def mark_then_note(item, extension, note=lt._note):
        with open("end", "w") as stream:
            stream.write(repr(time.monotonic()))
        note(item, extension)

    lt._note = mark_then_note
    """)

EXITED_THREAD = """
    def test_exited_thread():
        begin(pin=False)
        started = time.monotonic()
        worker = threading.Thread(target=occupy, args=(0.6,))
        worker.start()
        worker.join()
        time.sleep(max(0.0, 1.0 - (time.monotonic() - started)))
    """

REAL = pytest.mark.skipif(
    sys.platform != "linux"
    or not hasattr(os, "sched_setaffinity")
    or load_timeout.read_schedstat() is None
    or (os.cpu_count() or 1) < 2,
    reason="needs Linux schedstat and two CPUs to share one",
)


KILLED = " Timeout +"
LOCK = Path(tempfile.gettempdir()) / "popcorn-load-timeout-cases.lock"


@contextlib.contextmanager
def exclusive() -> Generator[None]:
    with LOCK.open("w") as stream:
        fcntl.flock(stream, fcntl.LOCK_EX)
        yield


def pinned_cpu() -> int:
    return max(os.sched_getaffinity(0))


@contextlib.contextmanager
def hogs(count: int, seconds: float = 15.0) -> Generator[None]:
    cpu = pinned_cpu()
    procs: list[subprocess.Popen[bytes]] = []
    with exclusive(), tempfile.TemporaryDirectory() as ready:
        try:
            for index in range(count):
                code = (
                    HOG.replace("@CPU@", str(cpu))
                    .replace("@SECONDS@", str(seconds))
                    .replace("@READY@", f"{ready}/{index}")
                )
                procs.append(subprocess.Popen([sys.executable, "-c", code]))
            deadline = time.monotonic() + 30
            while len(os.listdir(ready)) < count:
                if time.monotonic() > deadline:
                    pytest.fail("the busy loops did not start")
                time.sleep(0.05)
            yield
        finally:
            for proc in procs:
                proc.kill()
            for proc in procs:
                proc.wait()


@dataclass
class Inner:
    returncode: int
    output: str
    elapsed: float


def run_inner(
    directory: Path,
    body: str,
    *,
    plugin: bool = True,
    workers: int = 0,
    prelude: str = "",
    timeout: float = 0.8,
    conftest: bool = False,
) -> Inner:
    cpu = pinned_cpu()
    source = HEADER.replace("@CPU@", str(cpu)) + prelude + textwrap.dedent(body)
    (directory / "test_inner.py").write_text(source)
    args = [sys.executable, "-m", "pytest", "-p", "no:cacheprovider", "-q", "test_inner.py"]
    args += ["-o", f"timeout={timeout}", "-o", "timeout_method=thread"]
    if plugin:
        args += ["-p", "popcorn_build.load_timeout"]
    if conftest:
        args += ["-p", "conftest"]
    if workers:
        args += ["-n", str(workers)]
    env = {
        key: value for key, value in os.environ.items() if not key.startswith(("PYTEST_", "COV_"))
    }
    paths = [str(ROOT)]
    if conftest:
        paths.append(str(ROOT / "tests"))
    env["PYTHONPATH"] = os.pathsep.join(paths)
    proc = subprocess.Popen(
        args,
        cwd=directory,
        env=env,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        start_new_session=True,
    )
    try:
        output, _ = proc.communicate(timeout=25)
    finally:
        with contextlib.suppress(ProcessLookupError):
            os.killpg(proc.pid, signal.SIGKILL)
        proc.wait()
    ended = time.monotonic()
    marked = directory / "end"
    if marked.exists():
        ended = float(marked.read_text())
    started = float((directory / "start").read_text()) if (directory / "start").exists() else ended
    return Inner(proc.returncode, output, ended - started)


SPIN = """
    def test_spin():
        begin()
        spin()
    """


@REAL
@pytest.mark.timeout(180)
def test_starved_tests_pass_under_the_plugin_by_thread_and_by_signal(tmp_path: Path) -> None:
    passing = """
        def test_burn():
            begin()
            burn(0.15)

        @pytest.mark.timeout(0.8, method="signal")
        def test_signal_burn():
            begin()
            burn(0.15)

        def test_starved_child():
            begin(pin=False)
            child(0.15)
        """
    body = textwrap.dedent(passing) + textwrap.dedent(EXITED_THREAD)
    with hogs(6):
        result = run_inner(tmp_path, body)
    assert result.returncode == 0, result.output
    assert "4 passed" in result.output


@REAL
@pytest.mark.timeout(180)
def test_the_wait_of_an_exited_thread_is_lost_when_the_timer_samples_only_at_expiry(
    tmp_path: Path,
) -> None:
    prelude = "import popcorn_build.load_timeout as lt\nlt.SAMPLE_INTERVAL = 1e9\n"
    with hogs(6):
        result = run_inner(tmp_path, EXITED_THREAD, prelude=prelude)
    assert result.returncode == 1, result.output
    assert KILLED in result.output


@REAL
@pytest.mark.timeout(180)
def test_a_spinning_test_under_starvation_is_killed_at_four_times_its_timeout(
    tmp_path: Path,
) -> None:
    with hogs(6):
        result = run_inner(tmp_path, SPIN, prelude=MARK_KILL)
    assert result.returncode == 1
    assert KILLED in result.output
    assert "popcorn: extended test_inner.py::test_spin by" in result.output
    assert "s of run-queue wait" in result.output
    assert 2.5 < result.elapsed < 4.8, result.elapsed


@REAL
@pytest.mark.timeout(180)
def test_a_hang_without_starvation_is_killed_at_the_plain_timeout(tmp_path: Path) -> None:
    body = """
        def test_sleep():
            begin(pin=False)
            time.sleep(60)
        """
    result = run_inner(tmp_path, body)
    assert result.returncode == 1
    assert KILLED in result.output
    assert "run-queue wait" not in result.output
    assert result.elapsed < 2.5, result.elapsed


@REAL
@pytest.mark.timeout(180)
def test_the_signal_method_fails_a_spinning_test_naming_the_extension(tmp_path: Path) -> None:
    body = """
        @pytest.mark.timeout(0.4, method="signal")
        def test_spin():
            begin()
            spin()
        """
    with hogs(6):
        result = run_inner(tmp_path, body, prelude=MARK_KILL)
    assert result.returncode == 1
    assert "Failed: Timeout (>0.4s) from pytest-timeout." in result.output
    assert "1 failed" in result.output
    assert "popcorn: extended test_inner.py::test_spin by" in result.output


@REAL
@pytest.mark.timeout(180)
def test_an_xdist_kill_reports_the_extension_and_names_the_test(tmp_path: Path) -> None:
    with hogs(6):
        result = run_inner(tmp_path, SPIN, plugin=False, workers=1, conftest=True, timeout=0.4)
    assert result.returncode == 1, result.output
    assert "Timeout: test_inner.py::test_spin ran past 0.4 s plus" in result.output
    assert "s of run-queue wait, pytest-timeout killed the worker" in result.output
