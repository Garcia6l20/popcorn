"""A pytest-timeout timer that waits for the run-queue time the worker lost.

Under host load a worker spends part of a test runnable but not running, so a fixed limit kills a
test that is not slow. The timer reads the run-queue wait of every thread of the process from
`/proc/<pid>/task/<tid>/schedstat` every `SAMPLE_INTERVAL` seconds, and of its descendant processes
found through `/proc/<pid>/task/<tid>/children`. When the limit is reached it
credits the wait accrued since the previous deadline, at most the wall time of that round, and
re-arms for that long. A credit below the floor, or a deadline at `CAP_FACTOR` times the limit,
ends in the pytest-timeout kill. A test blocked on a lock or a socket earns no wait and dies at its
plain limit. The wait of a thread is credited up to its last sample, so a thread that starts and
exits between two samples earns nothing.

A read costs about 45 us per task, so 500 descendant tasks cost about 8 % of one CPU at the sampling
interval.

Load it with `-p popcorn_build.load_timeout` or register the module as a plugin. Where the
schedstat files are unreadable the hook declines and pytest-timeout arms its own timer.
"""

from __future__ import annotations

import enum
import os
import signal
import threading
import time
from collections.abc import Callable
from types import FrameType
from typing import Final, Protocol

import pytest
from pytest_timeout import (  # pyright: ignore[reportMissingTypeStubs]
    is_debugging,  # pyright: ignore[reportUnknownVariableType]
    timeout_sigalrm,  # pyright: ignore[reportUnknownVariableType]
    timeout_timer,  # pyright: ignore[reportUnknownVariableType]
)

SAMPLE_INTERVAL: Final = 0.25
CAP_FACTOR: Final = 4
FLOOR_SECONDS: Final = 0.05
FLOOR_FRACTION: Final = 0.01
SAMPLER_NAME: Final = "popcorn load timeout sampler"
"""The name of the sampler thread. A test that watches every thread leaves this one out."""


class TimeoutSettings(Protocol):
    """The fields of pytest-timeout's `Settings` this module reads."""

    @property
    def timeout(self) -> float: ...

    @property
    def method(self) -> str: ...

    @property
    def disable_debugger_detection(self) -> bool: ...


on_kill: Callable[[pytest.Item, TimeoutSettings, float], None] | None = None
"""Called with the item, its settings and the extension in seconds (0.0 when none) just before
the thread method kills the worker. Without it the kill prints the extension to the terminal."""


Task = tuple[int, int]


def _read_file(path: str) -> bytes:
    descriptor = os.open(path, os.O_RDONLY)
    try:
        chunks: list[bytes] = []
        while chunk := os.read(descriptor, 65536):
            chunks.append(chunk)
        return b"".join(chunks)
    finally:
        os.close(descriptor)


def _task_names(pid: int) -> list[str]:
    try:
        return os.listdir(f"/proc/{pid}/task")
    except OSError:
        return []


def _children(pid: int) -> list[int]:
    found: list[int] = []
    for name in _task_names(pid):
        try:
            found.extend(
                int(word) for word in _read_file(f"/proc/{pid}/task/{name}/children").split()
            )
        except OSError, ValueError:
            continue
    return found


def _process_waits(pid: int, strict: bool) -> dict[Task, int] | None:
    waits: dict[Task, int] = {}
    for name in _task_names(pid):
        try:
            fields = _read_file(f"/proc/{pid}/task/{name}/schedstat").split()
            waits[pid, int(name)] = int(fields[1])
        except FileNotFoundError, ProcessLookupError:
            continue
        except OSError, ValueError, IndexError:
            if strict:
                return None
    return waits


def read_schedstat() -> dict[Task, int] | None:
    """Read the run-queue wait in nanoseconds of every thread of this process and of its
    descendant processes.

    @return (pid, tid) to wait, or None where the files of this process are missing or
    unparsable. A task that exits during the read is left out, and so is a descendant whose
    files are unreadable.
    """
    me = os.getpid()
    own = _process_waits(me, strict=True)
    if not own:
        return None
    waits = dict(own)
    seen = {me}
    pending = _children(me)
    while pending:
        pid = pending.pop()
        if pid in seen:
            continue
        seen.add(pid)
        waits.update(_process_waits(pid, strict=False) or {})
        pending.extend(_children(pid))
    return waits


class RunQueue:
    """The run-queue wait of this process's threads and descendant processes since
    construction.

    The last value seen per (pid, tid) is kept for good, so the wait of a thread or a child that
    exited stays in the sum. A value below the last one of its key is a reused pid or tid and
    starts a new task.
    """

    def __init__(self, read: Callable[[], dict[Task, int] | None] | None = None) -> None:
        self._read = read or read_schedstat
        self._baseline: dict[Task, int] = {}
        self._last: dict[Task, int] = {}
        self._retired = 0
        first = self._read()
        self.readable = first is not None
        if first is not None:
            self._baseline = dict(first)
            self._last = dict(first)

    def sample(self, skip: Task | None = None) -> None:
        """Record the current wait of every task except `skip`."""
        current = self._read()
        if current is None:
            return
        for task, value in current.items():
            if task == skip:
                continue
            last = self._last.get(task)
            if last is not None and value < last:
                self._retired += last - self._baseline.get(task, 0)
                self._baseline[task] = 0
            self._last[task] = value

    def wait(self) -> float:
        """The wait in seconds recorded since construction."""
        live = sum(last - self._baseline.get(task, 0) for task, last in self._last.items())
        return (self._retired + live) / 1e9


class Verdict(enum.Enum):
    """What `Deadline.settle` decided at a due deadline."""

    EXTENDED = enum.auto()
    KILL = enum.auto()
    ABANDONED = enum.auto()


class Deadline:
    """A timeout of `base` seconds that moves by the run-queue wait credited to it.

    Each round credits the wait not yet credited, at most the wall time since the previous
    round. That keeps N runnable threads from earning N seconds per second.
    """

    def __init__(self, base: float, clock: Callable[[], float], queue: RunQueue) -> None:
        self.base = base
        self.start = clock()
        self.at = self.start + base
        self.extension = 0.0
        self._clock = clock
        self._queue = queue
        self._round = self.start
        self._consumed = 0.0

    def remaining(self) -> float:
        """Seconds to the current deadline, negative once it passed."""
        return self.at - self._clock()

    def due(self) -> bool:
        """Whether the current deadline passed."""
        return self._clock() >= self.at

    def until_cap(self) -> float:
        """Seconds to the latest deadline this test can have, `CAP_FACTOR` times its limit."""
        return self.start + CAP_FACTOR * self.base - self._clock()

    def extend(self) -> float | None:
        """Move a due deadline by the credited wait.

        @return the seconds added, or None when the test is to be killed
        """
        now = self._clock()
        cap = self.start + CAP_FACTOR * self.base
        wait = self._queue.wait()
        fresh = wait - self._consumed
        self._consumed = wait
        credit = min(fresh, now - self._round)
        self._round = now
        if now >= cap or credit < max(FLOOR_SECONDS, FLOOR_FRACTION * self.base):
            return None
        moved = min(now + credit, cap) - self.at
        self.at += moved
        self.extension += moved
        return moved

    def settle(self, debugging: bool) -> Verdict:
        """Decide a due deadline: leave it to the debugger, move it, or kill."""
        if debugging:
            return Verdict.ABANDONED
        return Verdict.KILL if self.extend() is None else Verdict.EXTENDED


def _until_kill(
    deadline: Deadline,
    queue: RunQueue,
    stop: threading.Event,
    debugging: Callable[[], bool],
) -> bool:
    skip = (os.getpid(), threading.get_native_id())
    while not stop.wait(max(0.0, min(SAMPLE_INTERVAL, deadline.remaining()))):
        queue.sample(skip)
        if not deadline.due():
            continue
        match deadline.settle(debugging()):
            case Verdict.EXTENDED:
                continue
            case Verdict.ABANDONED:
                return False
            case Verdict.KILL:
                return True
    return False


def watch(
    deadline: Deadline,
    queue: RunQueue,
    stop: threading.Event,
    debugging: Callable[[], bool],
    fire: Callable[[float], None],
    lock: threading.Lock,
) -> None:
    """Sample the run queue until `stop` is set, and call `fire` with the extension at a kill.

    A kill and a cancel exclude each other through @p lock: a test cancelled before the kill took
    the lock is never killed. An exception of the sampling itself keeps the hard cap: the test is
    killed at `CAP_FACTOR` times its limit.
    """
    try:
        kill = _until_kill(deadline, queue, stop, debugging)
    except Exception:
        kill = not stop.wait(max(0.0, deadline.until_cap()))
    if not kill:
        return
    with lock:
        if not stop.is_set():
            fire(deadline.extension)


def stop_watch(stop: threading.Event, lock: threading.Lock) -> None:
    """Ask a `watch` to end. A kill that already took @p lock finishes before this returns."""
    with lock:
        stop.set()


def _note(item: pytest.Item, extension: float) -> None:
    if extension > 0:
        item.config.get_terminal_writer().line(
            f"popcorn: extended {item.nodeid} by {extension:.1f} s of run-queue wait"
        )


def _kill(item: pytest.Item, settings: TimeoutSettings, extension: float) -> None:
    try:
        if on_kill is not None:
            on_kill(item, settings, extension)
        else:
            _note(item, extension)
    finally:
        timeout_timer(item, settings)


@pytest.hookimpl(tryfirst=True)
def pytest_timeout_set_timer(item: pytest.Item, settings: TimeoutSettings) -> bool | None:
    queue = RunQueue()
    if not queue.readable:
        return None
    use_signal = (
        settings.method == "signal" and threading.current_thread() is threading.main_thread()
    )
    deadline = Deadline(settings.timeout, time.monotonic, queue)
    stop = threading.Event()
    lock = threading.Lock()

    def debugging() -> bool:
        return not settings.disable_debugger_detection and is_debugging()

    if use_signal:
        main_ident = threading.main_thread().ident
        assert main_ident is not None

        def handler(signum: int, frame: FrameType | None) -> None:
            __tracebackhide__ = True
            timeout_sigalrm(item, settings)

        def fire(extension: float) -> None:
            try:
                _note(item, extension)
            finally:
                signal.pthread_kill(main_ident, signal.SIGALRM)

        signal.signal(signal.SIGALRM, handler)
    else:

        def fire(extension: float) -> None:
            _kill(item, settings, extension)

    thread = threading.Thread(
        target=watch,
        args=(deadline, queue, stop, debugging, fire, lock),
        name=SAMPLER_NAME,
        daemon=True,
    )

    def cancel() -> None:
        try:
            stop_watch(stop, lock)
            thread.join()
        finally:
            if use_signal:
                signal.signal(signal.SIGALRM, signal.SIG_DFL)

    item.cancel_timeout = cancel  # pyright: ignore[reportAttributeAccessIssue]
    thread.start()
    return True
