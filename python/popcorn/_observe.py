"""Coverage, full traces, the trace ring and log capture of one machine."""

from __future__ import annotations

import logging
import os
from collections.abc import Callable, Iterable, Sequence
from pathlib import Path

from popcorn import _core
from popcorn._enums import StopReason
from popcorn._image import Image, Location
from popcorn._refs import Pending
from popcorn.coverage import Coverage
from popcorn.trace import (
    Block,
    Call,
    Clock,
    Cut,
    Irq,
    Loop,
    Mem,
    Mmio,
    Rebase,
    Record,
    Sleep,
    Stop,
    TraceKind,
    read,
)
from popcorn.units import VirtualTime

_LOG = logging.getLogger("popcorn")

type Ranges = Iterable[tuple[int, int]]
"""Code ranges as (first address, size in bytes)."""


def _rows(ranges: Ranges | None) -> list[tuple[str, int, int]]:
    return [(f"{start:#010x}", start, size) for start, size in ranges or ()]


class MachineCoverage:
    """Block and edge coverage of one machine, `m.coverage`.

    Counting runs natively, no Python call per block. Counters are cumulative across restores
    and kept by `disable()`, zeroed by `clear()`.
    """

    __slots__ = ("_check", "_handle", "_images")

    def __init__(
        self,
        handle: _core.MachineHandle,
        images: Callable[[], Sequence[Image]],
        check: Callable[[], None],
    ) -> None:
        """Wrap a machine. `Machine.coverage` builds it."""
        self._handle = handle
        self._images = images
        self._check = check

    def enable(
        self,
        ranges: Ranges | None = None,
        functions: Iterable[str] | None = None,
        *,
        unmodelled: bool = False,
    ) -> None:
        """Start counting over `ranges` and the code of `functions`, every executable segment
        of the loaded and symbols-only images when both are None. A function name takes the forms
        `Machine.sym` takes, and a name that two loaded images hold in one form resolves to the
        first loaded image. Enabling again adds ranges.

        With `unmodelled`, the CPU accesses to registers no model implements are counted per
        accessing instruction too, and `collect()` carries them in `CoverageGroup.unmodelled`.
        That installs the exact-pc hook on the peripheral windows, which makes every load and
        store to them slower until `disable()`. Enabling again without it stops the recording.

        Raises:
            SymbolError: No loaded or symbols-only image has a function name.
            ConfigError: A range is empty, starts at an odd address or leaves the 32-bit address
                space.
            MachineRunning: The machine is busy, outside its handlers.
        """
        self._check()
        rows = _rows(ranges)
        if functions is not None:
            rows += self._handle.function_ranges(list(functions))
        if not rows and (ranges is not None or functions is not None):
            return
        self._handle.enable_coverage(rows, unmodelled)

    def disable(self) -> None:
        """Stop counting, keeping the counters."""
        self._check()
        self._handle.disable_coverage()

    def clear(self) -> None:
        """Zero every counter, ranges kept."""
        self._check()
        self._handle.clear_coverage()

    @property
    def enabled(self) -> bool:
        """Whether coverage is being counted."""
        return self._handle.coverage_enabled()

    def collect(self) -> Coverage:
        """The coverage counted so far, one group over the loaded images, then the symbols-only
        images.

        ELF images are recorded by absolute path and digest, others as raw images.
        """
        self._check()
        images = self._images()
        sources = [
            os.path.abspath(image.path) if image.is_elf and image.path is not None else ""
            for image in (*(i for i in images if i.loaded), *(i for i in images if not i.loaded))
        ]
        return Coverage(self._handle.coverage_pcov(sources))

    def save(self, path: str | os.PathLike[str]) -> Coverage:
        """Write the coverage so far to a `.pcov` file and return it.

        Args:
            path: The file to write.
        """
        coverage = self.collect()
        coverage.save(path)
        return coverage

    def merge_into(self, path: str | os.PathLike[str]) -> Coverage:
        """Add the coverage so far to a `.pcov` file, a worker's file, and return the sum.

        Args:
            path: The file to add to.
        """
        return self.collect().merge_into(path)


class TraceRecording:
    """A `.pctr` trace being written, from `Machine.trace`."""

    __slots__ = ("_native", "path")

    def __init__(self, native: _core.TraceHandle, path: Path) -> None:
        """Wrap a native trace. `Machine.trace` builds it."""
        self._native = native
        self.path = path

    @property
    def records(self) -> int:
        """Records written so far, name and time records included."""
        return self._native.records()

    @property
    def size(self) -> int:
        """Bytes written so far, the file size once closed."""
        return self._native.size()

    def close_command(self) -> _core.AccessOp:
        """`close` as a native command a running machine runs at a block boundary."""
        return self._native.command_close()

    def close(self) -> None:
        """Stop tracing and close the file, what leaving the `with` block does.

        Raises:
            FormatError: A write, the flush or the close failed, `popcorn._obs.FormatError`.
        """
        self._native.close()


def open_trace(
    handle: _core.MachineHandle,
    kinds: Iterable[TraceKind],
    path: str | os.PathLike[str],
    ranges: Ranges | None,
    functions: Iterable[str] | None,
) -> TraceRecording:
    """Start a trace for `Machine.trace`."""
    rows = _rows(ranges)
    if functions is not None:
        rows += handle.function_ranges(list(functions))
    target = Path(path)
    native = handle.open_trace(os.fspath(target), sorted({int(k) for k in kinds}), rows)
    return TraceRecording(native, target)


class ProfileRecording:
    """A native profile sink fed by a machine, from `Machine._profile`, then its aggregates.

    Leaving the block removes the sink, which withdraws its loop report request, and takes the
    aggregates, on the machine's thread. Inside a free run that happens at the next boundary:
    `result` is readable once `closed` is True, after the run halts or once `wait_closed()`
    returned.
    """

    __slots__ = ("_closing", "_native", "release_for_link")

    def __init__(self, native: _core.ProfileHandle) -> None:
        """Wrap a native profile. `Machine._profile` builds it."""
        self._native = native
        self._closing: Pending[tuple[object, VirtualTime]] | None = None
        self.release_for_link: Callable[[str], None] | None = None
        """Called with the member name when the machine joins a `System` while the profile is
        open, to close it first, as the pytest plugin does for the profiles it opened. None
        refuses the machine."""

    @property
    def closed(self) -> bool:
        """Whether the aggregates were taken."""
        return self._native.closed()

    @property
    def result(self) -> _core.ProfileResult:
        """The aggregates taken at the close.

        Raises:
            MachineRunning: The profile is open, or its close is still queued on a free run.
        """
        return self._native.result()

    async def wait_closed(self) -> None:
        """Wait for a close posted to a free run. Returns at once when no close is queued."""
        closing, self._closing = self._closing, None
        if closing is not None:
            await closing

    def close_command(self) -> _core.AccessOp:
        """`close` as a native command a running machine runs at a block boundary."""
        return self._native.command_close()

    def posted(self, closing: Pending[tuple[object, VirtualTime]]) -> None:
        """Keep the close posted to a free run, for `wait_closed`."""
        self._closing = closing

    def close(self) -> None:
        """Remove the sink, which withdraws its loop report request, and take the aggregates,
        what leaving the `with` block does on a parked machine.

        Raises:
            MachineRunning: Called from a handler of a running slice.
            MachineClosed: The machine was closed.
        """
        self._native.close()


def open_profile(
    handle: _core.MachineHandle,
    *,
    call_stacks: bool,
    loop_reports: int,
    burst_window_ps: int,
    logged_registers: Iterable[int],
    write_log_limit: int,
    max_call_depth: int,
    write_clock_domain: str = "",
    reload_key_ids: Iterable[int] = (),
    reload_change_ids: Iterable[int] = (),
    reload_values: Iterable[int] = (),
) -> ProfileRecording:
    """Start a profile for `Machine._profile`."""
    settings = _core.ProfileOptions()
    settings.call_stacks = call_stacks
    settings.loop_reports = loop_reports
    settings.burst_window_ps = burst_window_ps
    settings.logged_registers = list(logged_registers)
    settings.write_log_limit = write_log_limit
    settings.max_call_depth = max_call_depth
    settings.write_clock_domain = write_clock_domain
    settings.reload_key_ids = list(reload_key_ids)
    settings.reload_change_ids = list(reload_change_ids)
    settings.reload_values = list(reload_values)
    return ProfileRecording(handle.open_profile(settings))


class Ring:
    """The always-on trace ring of a machine, `m.ring`: its most recent records."""

    __slots__ = ("_check", "_handle", "_idle", "_locate")

    def __init__(
        self,
        handle: _core.MachineHandle,
        locate: Callable[[int], Location],
        check: Callable[[], None],
        idle: Callable[[], None],
    ) -> None:
        """Wrap a machine. `Machine.ring` builds it."""
        self._handle = handle
        self._locate = locate
        self._check = check
        self._idle = idle

    def clear(self) -> None:
        """Drop every kept record. The next records count their time from now.

        Raises:
            MachineRunning: The machine is busy, from its handlers too.
        """
        self._idle()
        self._handle.clear_ring()

    @property
    def blocks(self) -> bool:
        """Whether each executed block adds a BLOCK record, off by default. Machine
        configuration: not in snapshots, kept across `Machine.restore`. With it on, a tight loop
        fills the ring in a few thousand blocks and pushes out older records.

        Raises:
            TypeError: A value set is not a bool.
            MachineRunning: The machine is busy. Setting raises from its handlers too.
        """
        return self._handle.ring_blocks()

    @blocks.setter
    def blocks(self, on: bool) -> None:
        checked = _checked_flag(on)
        self._idle()
        self._handle.set_ring_blocks(checked)

    def records(self) -> list[Record]:
        """The kept records, oldest first, registers and symbols named."""
        import tempfile

        self._check()
        with tempfile.TemporaryDirectory(prefix="popcorn-ring-") as directory:
            path = Path(directory) / "ring.pctr"
            self._handle.write_ring(os.fspath(path))
            return list(read(path))

    def dump(self, *, last: int | None = None, collapse: bool = False) -> str:
        """The kept records, one line each: instruction count, kind, symbolized pc, detail.

        Args:
            last: Keep only the last `last` lines, after a first line counting those left out.
                None keeps every line.
            collapse: Print a group of up to 8 records repeated back to back, times aside, once,
                then one line with the repeat count and the time of the last repeat. A poll
                loop then takes a few lines instead of the whole ring.

        Raises:
            ValueError: `last` is below 1.
        """
        if last is not None and last < 1:
            raise ValueError(f"last must be at least 1, not {last}")
        lines = [(record.time, self._body(record)) for record in self.records()]
        text = collapsed(lines) if collapse else [f"{time:>12} {body}" for time, body in lines]
        if last is not None and len(text) > last:
            hidden = len(text) - last
            text = [f"... {hidden} earlier line{'s' if hidden != 1 else ''}", *text[-last:]]
        return "\n".join(text)

    def _body(self, record: Record) -> str:
        match record:
            case Block(_, pc, icount):
                return f"block {self._locate(pc)} {icount} insn"
            case Mem(_, pc, address, value, size, write):
                access = f"{'write' if write else 'read'}{size * 8} {address:#010x}"
                return f"mem   {access} = {value:#x} at {self._locate(pc)}"
            case Mmio(_, pc, address, value, size, write, register):
                access = (
                    f"{'write' if write else 'read'}{size * 8} {register or f'{address:#010x}'}"
                )
                return f"mmio  {access} = {value:#x} at {self._locate(pc)}"
            case Irq(_, number, enter):
                return f"irq   {'enter' if enter else 'exit'} {number}"
            case Call(_, pc, r0, symbol):
                return f"call  {symbol or self._locate(pc)} r0={r0:#x}"
            case Stop(_, pc, reason):
                return f"stop  {StopReason(reason).name} at {self._locate(pc)}"
            case Sleep() | Clock() | Cut() | Loop() | Rebase():
                return type(record).__name__.lower()


def _checked_flag(on: object) -> bool:
    if not isinstance(on, bool):
        raise TypeError(f"Ring.blocks takes a bool, not {type(on).__name__}")
    return on


_PERIOD = 8


def collapsed(lines: Sequence[tuple[int, str]]) -> list[str]:
    """`lines` of (time, text) as `Ring.dump(collapse=True)` prints them. At each line, the
    period of up to 8 lines whose back-to-back repeats cover the most lines wins, the shorter on
    a tie."""
    bodies = [body for _, body in lines]
    out: list[str] = []
    i = 0
    while i < len(lines):
        best_period, best_repeats = 0, 1
        for period in range(1, _PERIOD + 1):
            if i + 2 * period > len(lines):
                break
            group = bodies[i : i + period]
            repeats = 1
            while bodies[i + repeats * period : i + (repeats + 1) * period] == group:
                repeats += 1
            if repeats > 1 and repeats * period > best_repeats * best_period:
                best_period, best_repeats = period, repeats
        if best_period == 0:
            out.append(f"{lines[i][0]:>12} {bodies[i]}")
            i += 1
            continue
        out.extend(f"{time:>12} {body}" for time, body in lines[i : i + best_period])
        i += best_period * best_repeats
        more = best_repeats - 1
        what = "record" if best_period == 1 else f"{best_period} records"
        out.append(
            f"{'':>12} ... {what} repeated {more} more time{'s' if more != 1 else ''}, "
            f"last at {lines[i - best_period][0]}"
        )
    return out


def forward_log(name: str, record: _core.LogRecord, time_ps: int) -> None:
    """Send a log record of the machine `name` to the `popcorn` logger at WARNING, its fields,
    the machine name and the virtual time it was logged at as extras."""
    _LOG.warning(
        "%s: %s",
        name,
        record.message,
        extra={
            "popcorn_machine": name,
            "popcorn_kind": record.kind.name,
            "popcorn_peripheral": record.peripheral,
            "popcorn_register": record.reg,
            "popcorn_offset": record.offset,
            "popcorn_pc": record.pc,
            "popcorn_write": record.write,
            "popcorn_time": VirtualTime(time_ps),
        },
    )


class LogForwarder:
    """Forwards the log records of one machine through `forward_log` under `name`, which a
    rename changes for the records forwarded after it."""

    __slots__ = ("name",)

    def __init__(self, name: str) -> None:
        self.name = name

    def __call__(self, record: _core.LogRecord, time_ps: int) -> None:
        forward_log(self.name, record, time_ps)
