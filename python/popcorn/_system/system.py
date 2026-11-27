from __future__ import annotations

import asyncio
import concurrent.futures
import contextlib
import logging
import weakref
from collections.abc import AsyncGenerator, Callable, Mapping, Sequence
from dataclasses import replace
from types import TracebackType
from typing import TYPE_CHECKING, Any, Literal, cast, overload, override

from popcorn import _core
from popcorn._enums import ResetKind, StopReason
from popcorn._errors import (
    ConfigError,
    EmulationError,
    MachineBusy,
    MachineRunning,
    ModelError,
    raise_first,
)
from popcorn._host import awaited, watch_awaits
from popcorn._stop import Stop
from popcorn._system.checks import (
    check_every,
    check_member,
    check_target,
    end_error,
    offsets_of,
    on_loop,
    release_profile,
    unmark,
)
from popcorn._system.description import SystemSnapshot, SystemStop
from popcorn._system.goals import Goal, Pause, Wait, held_of, reached_of, reached_waits
from popcorn._system.links import (
    PARITY,
    STOP_BITS,
    I2CBus,
    Medium,
    SpiBus,
    UartLink,
    check_bus,
    check_i2c,
    check_line,
    medium_of,
    named_kind,
)
from popcorn._system.taps import I2CTap, SpiTap, UartTap
from popcorn._system.wiring import I2CWired, LinkWires, SpiWired, Wired
from popcorn.units import VirtualDuration, VirtualTime

if TYPE_CHECKING:
    from popcorn._machine import Machine
    from popcorn._streams import UartPorts

_WATCHDOG = 5.0
_LOG = logging.getLogger("popcorn")
_UNDELIVERED = "a member stop the last run found is not delivered yet: run the system on first"


class System:
    """Several machines, its members, on one virtual clock, their UARTs linked by `UartLink`s.

        async with asyncio.timeout(10):
            stop = await system.run(for_=ms(100))

    Each member runs on its own machine thread. Members meet at a barrier every quantum Q, the
    smallest link latency, at system times k Q from system start, and every frame reaches its
    receiver at exactly its sender's stop-bit end plus the link's latency. Results depend only
    on the members' inputs and the latencies, never on Q, the slicing, the wall timing or the
    threads.

    A member's local time, `Machine.time`, counts from its own reset. Its system time is its
    local time plus its base, fixed at construction by `offsets` and moved by a reset of the
    member, so system time runs on unchanged across it.

    Member goals: a member's `run`, `step`, `wait_for`, stream reads and `running()` become goals
    on the system's clock, one per member. Goals posted in one turn of the event loop start
    together, each at its member's position:

        a_stop, b_stop = await asyncio.gather(a.run(until="f_a"), b.run(until="f_b"))

    A member whose goal stops waits exactly at its stop, parked, and the system waits with it. The
    task that posted the goal holds it. `gather`, `TaskGroup`, `shield` and `ensure_future` post
    from a child task of their own, which releases the member as soon as it ends. The member is
    released when its holder finishes, or awaits a popcorn future of another machine, or at the next
    system `run`, `wait_for`, `start`, `snapshot` or `restore`. A new goal on it before that starts
    exactly at its stop, also after unrelated awaits such as `asyncio.sleep`. A released member runs
    its core from its stop in the next system `run`. While member goals run, members without a goal
    are halted: their cores execute nothing, their clocks, peripherals and DMA follow system time,
    their DBGMCU freeze bits apply. `member.halt()` halts a member where it stands, released from
    its goal's stop or not, one that never had a goal too: its core executes nothing in system runs
    either, until its next goal or reset. A task that keeps a member parked while it awaits
    something only a peer's goal can complete waits forever, and so does one that awaits its own
    member's future that needs time to pass, such as a write at a later time: nothing runs while the
    member is parked. After 5 s a warning names the member and the task, `member.halt()` releases
    it, halted. Cancelling a goal's task withdraws the goal at the next pause, where the member then
    stands, a point that depends on wall timing. A goal posted while other goals run is admitted at
    the next pause, also wall-dependent. An error a member raises, from a handler or a model, stops
    the system: every pending goal fails with that error, noted with the member and its system time,
    and a goal stopped before it keeps its stop.

    Inside a member's own `running()`, its `wait_for`, stream reads and `elapse` wait as on a
    lone machine's free run, several at once: the run's goal stops for any of them, each
    resolves at its own stop, and the run goes on exactly from that stop for the others. A
    member stop, a breakpoint, FAULT or a handler's `stop()`, ends the run instead: every wait
    returns it, later waits return it, and leaving `running()` raises it. Where a wait starts
    depends on wall timing, as on a lone machine, except for waits called before the body's
    first await. Cancelling a wait lets the member run on. `Reached` waits for several addresses
    each stop at their own address, ADDRESS. A new wait whose member stands at its address leaves
    it first, as `run(until=)` does. Once the member executed an instruction after the wait
    began, standing at the address is its stop, also where the run's goal is re-posted for
    another wait. That depends on instruction counts only. `run` and `step` inside it raise
    MachineBusy, as on a lone machine's free run, and no budget applies.

    The system's own free run, `running()` or `start()` and `halt()`, runs every member's core
    as inside its own `running()`, all at once, until halted:

        async with system.running():
            stop = await controller.wait_for(controller.ref.var("done").eq(1))

    `wait_for` waits on the whole system instead, a predicate asked at fixed check points of
    system time, each a TIME stop: exact, and refused inside the free run.

    A member while the system exists: sync reads and writes raise MachineRunning while the system
    runs, and while the member has a pending goal, since its position at a pause depends on the
    quantum. They are allowed on a halted member while the system is stopped. `start`,
    `snapshot` and `restore` of a member raise MachineBusy, `halt` halts it, and `reset` goes
    through `System.reset`. `snapshot` and `restore` take and give back the whole
    system's state, every member included, while it is stopped. Its
    Python callbacks run on its own thread, concurrently with other members' callbacks: Python
    state they share sees an order that depends on thread timing, so keep callback state per
    member and couple members through links. The system owns the members' UARTs named in links:
    frames each transmits still reach its own `port`, whose `write` raises RuntimeError until
    `close()`. `tap` shows the frames on a link, injects, replaces or drops frames, and cuts
    the line for a window of system time.

    The system holds its members until `close()`, also run by `with`.
    """

    __slots__ = (
        "__weakref__",
        "_admitting",
        "_closed",
        "_ends",
        "_failed",
        "_flight",
        "_free",
        "_free_error",
        "_goal_cap",
        "_goals",
        "_halt_task",
        "_halting",
        "_halts",
        "_handle",
        "_index",
        "_kicking",
        "_loop",
        "_machines",
        "_media",
        "_names",
        "_native",
        "_opens",
        "_origin",
        "_pausing",
        "_realtime",
        "_rebuilds",
        "_run_ends",
        "_system_run",
        "_taps",
        "_target",
        "_tokens",
        "_undecided",
        "_unlink",
        "_waits",
        "_warned",
        "_withdrawals",
    )

    def __init__(
        self,
        members: Mapping[str, Machine],
        links: Sequence[UartLink | SpiBus | I2CBus],
        *,
        offsets: Mapping[str, VirtualDuration] | None = None,
        on_member_reset: Literal["reset", "stop"] = "reset",
        goal_cap: VirtualDuration | None = None,
        slice_instructions: int = 1_000_000,
        slice_wall_budget: float = 1e-3,
    ) -> None:
        """Link `members` by `links` and fix each member's system time.

        Args:
            members: The members by name, each the `Machine` of that name, parked.
            links: The links, at least one.
            offsets: System time of each member's current local time, 0 for an absent one, at
                least 0. A member booted to `main` at 408 us of its own time, with offset 0,
                stands at system time 0: its `Machine.time` stays 408 us ahead of
                `time_of(name)` until its next reset. Tap times and `SystemStop.time` are
                system times, `Stop.time` is the member's own.
            on_member_reset: What a firmware or watchdog reset of a member that runs its core
                does: "reset" resets it and runs on, "stop" ends the run with RESET_REQUEST.
            goal_cap: Virtual time a member goal may run from its start, None for no cap: a goal
                whose member sleeps while its peers keep scheduling events stops with TIME,
                detail `goal cap`, once its start plus the cap is reached.
            slice_instructions: Instructions after which a member's slice serves its machine's
                requests, above 0.
            slice_wall_budget: Wall seconds after which it does, above 0.

        Raises:
            ConfigError: A member named apart from its key, `members.<name>`, already in a linked
                system, built with `on_reset_request="reset"` or with a profile open, or no link,
                `links`, or a link that
                is neither a `UartLink` nor an `SpiBus` nor an `I2CBus`, `links[i]`, or an SPI end,
                `links[i].master` or `links[i].slaves[<chip select>]`, that is not an SPI of a
                member, a master SPI with a board controller, a slave SPI with a board controller or
                a board device, an SPI in two links, a chip select on an unbonded pad of the
                master's package, key `pin`, or an I2C end, `links[i].ports[j]`, that is not an I2C
                of a member, a controller I2C with a board controller, a target I2C with a board
                controller or a board target, a target on the controller's member, an I2C in two
                links, or a bus with no target, `links[i].ports`, or a link end that is not a UART
                of a member, a UART in two links or bridged to a pty, or whose CTS input
                `UartStream.set_cts` left not ready or with a change pending, or whose model takes
                no frames from a wire, such as a plugin UART implementing only `periph::uart_port`,
                `links[i].a` or `links[i].b`, a value out of range, `links[i].latency`, `.baud`,
                `.data_bits`, `.stop_bits` or `.parity`, or an offset of no member or below 0,
                `offsets.<name>`.
            MachineBusy: A member is busy.
            ValueError: `slice_instructions`, `slice_wall_budget` or `goal_cap` not above 0.
            TypeError: `goal_cap` is no VirtualDuration.
        """
        if slice_instructions <= 0 or not slice_wall_budget > 0:
            raise ValueError("slice_instructions and slice_wall_budget must be above 0")
        if goal_cap is not None:
            if not isinstance(cast(object, goal_cap), VirtualDuration):
                raise TypeError(
                    f"goal_cap must be a VirtualDuration, not {type(goal_cap).__name__}"
                )
            if goal_cap.ps <= 0:
                raise ValueError("goal_cap must be above 0")
        if on_member_reset not in ("reset", "stop"):
            raise ConfigError(
                f"on_member_reset: {on_member_reset!r} is neither 'reset' nor 'stop'",
                key="on_member_reset",
                expected="'reset' or 'stop'",
            )
        self._closed = True
        self._names = list(members)
        self._machines = dict(members)
        self._index = {name: index for index, name in enumerate(self._names)}
        for name, machine in self._machines.items():
            check_member(name, machine)
        if not links:
            raise ConfigError("a linked system needs a link", key="links", expected="a link")
        media = [medium_of(index, link) for index, link in enumerate(cast(Sequence[object], links))]
        offset_ps = offsets_of(self._names, offsets or {})
        self._media: list[Wired] = []
        self._taps: dict[int, UartTap | SpiTap | I2CTap] = {}
        self._handle = _core.SystemHandle(
            slice_instructions, max(1, round(slice_wall_budget * 1e9))
        )
        for name in self._names:
            native = self._machines[name]._handle  # pyright: ignore[reportPrivateUsage]
            self._handle.add_member(native, name, on_member_reset == "stop")
        used: set[tuple[str, str]] = set()
        for index, link in enumerate(media):
            self._media.append(self._build(index, link, used))
        for name, machine in self._machines.items():
            release_profile(name, machine)
        self._handle.start(offset_ps)
        self._unlink = weakref.finalize(self, unmark, self._mark_linked())
        self._origin = max(offset_ps)
        self._closed = False
        self._failed: BaseException | None = None
        self._flight: asyncio.Future[Pause] | None = None
        self._native: _core.HostFuture | None = None
        self._free = False
        self._realtime = False
        self._halting = False
        self._halt_task: asyncio.Future[None] | None = None
        self._loop: asyncio.AbstractEventLoop | None = None
        self._ends: list[tuple[int, Stop]] = []
        self._free_error: BaseException | None = None
        self._pausing = False
        self._target: int | None = None
        self._goal_cap = None if goal_cap is None else goal_cap.ps
        self._goals: dict[int, Goal] = {}
        self._opens: dict[int, Goal] = {}
        self._waits: dict[int, list[Wait]] = {}
        self._rebuilds: set[int] = set()
        self._run_ends: dict[int, Stop] = {}
        self._undecided: dict[int, asyncio.Task[object] | None] = {}
        self._withdrawals: set[int] = set()
        self._halts: set[int] = set()
        self._warned: set[tuple[int, int]] = set()
        self._system_run = False
        self._kicking = False
        self._admitting = 0
        self._tokens = [
            self._machines[name]._handle.log_token()  # pyright: ignore[reportPrivateUsage]
            for name in self._names
        ]
        for machine in self._machines.values():
            machine._system = cast(Any, weakref.ref(self))  # pyright: ignore[reportPrivateUsage]
        watch_awaits(self)

    def _build(self, index: int, link: Medium, used: set[tuple[str, str]]) -> Wired:
        match link:
            case UartLink():
                return self._add_uart(index, link, used)
            case SpiBus():
                return self._add_spi(index, link, used)
            case I2CBus():
                return self._add_i2c(index, link, used)

    def _add_spi(self, index: int, bus: SpiBus, used: set[tuple[str, str]]) -> SpiWired:
        lines = check_bus(index, bus).lines
        master, master_unit = self._bus_end(f"links[{index}].master", bus.master, used, "SPI")
        spec = _core.SpiBusSpec()
        spec.master = master
        spec.master_unit = master_unit
        spec.latency_ps = bus.latency.ps
        keys: list[str] = []
        ends: list[str] = [f"{self._names[master]}.{master_unit}"]
        selects: list[str | None] = []
        slaves: list[_core.SpiSlaveSpec] = []
        for select, end in bus.slaves.items():
            key = f"links[{index}].slaves[{select!r}]"
            member, unit = self._bus_end(key, end, used, "SPI")
            port, pin = lines[select]
            slave = _core.SpiSlaveSpec()
            slave.member = member
            slave.unit = unit
            slave.cs_port = port
            slave.cs_pin = pin
            slaves.append(slave)
            keys.append(key)
            ends.append(f"{self._names[member]}.{unit}")
            selects.append(None if pin is None else select.partition(".")[2])
        spec.slaves = slaves
        try:
            number = self._handle.add_spi_bus(spec)
        except ConfigError as error:
            if error.key == "master":
                raise end_error(error, f"links[{index}].master") from error
            if error.key.startswith("slaves["):
                raise end_error(error, keys[int(error.key[len("slaves[") : -1])]) from error
            raise
        return SpiWired(tuple(ends), tuple(selects), number)

    def _add_i2c(self, index: int, bus: I2CBus, used: set[tuple[str, str]]) -> I2CWired:
        keys = [key for key, _, _ in check_i2c(index, bus)]
        ends = [
            self._bus_end(key, port, used, "I2C") for key, port in zip(keys, bus.ports, strict=True)
        ]
        spec = _core.I2CBusSpec()
        spec.controller, spec.controller_unit = ends[0]
        spec.latency_ps = bus.latency.ps
        targets: list[_core.I2CTargetSpec] = []
        for member, unit in ends[1:]:
            target = _core.I2CTargetSpec()
            target.member = member
            target.unit = unit
            targets.append(target)
        spec.targets = targets
        try:
            number = self._handle.add_i2c_bus(spec)
        except ConfigError as error:
            if error.key == "controller":
                raise end_error(error, keys[0]) from error
            if error.key.startswith("targets["):
                raise end_error(error, keys[1 + int(error.key[len("targets[") : -1])]) from error
            raise
        return I2CWired(tuple(f"{self._names[member]}.{unit}" for member, unit in ends), number)

    def _bus_end(
        self, key: str, end: str, used: set[tuple[str, str]], kind: str
    ) -> tuple[int, str]:
        given = cast(object, end)
        name, _, unit = end.partition(".") if isinstance(given, str) else ("", "", "")
        machine = self._machines.get(name)
        if machine is None:
            raise ConfigError(
                f"{key}: {end!r} names no member {kind}", key=key, expected=f"'<member>.<{kind}>'"
            )
        serving = machine._ports.serving(unit)  # pyright: ignore[reportPrivateUsage]
        if (name, serving) in used:
            raise ConfigError(
                f"{key}: {name}.{serving} is in two links", key=key, expected=f"a free {kind}"
            )
        used.add((name, serving))
        return self._index[name], serving

    def _add_uart(self, index: int, link: UartLink, used: set[tuple[str, str]]) -> LinkWires:
        word_bits = check_line(index, link)
        ends = [self._end(index, side, end, used) for side, end in (("a", link.a), ("b", link.b))]
        wires: list[int] = []
        for side, (sender, sender_link, _), (receiver, receiver_link, unit) in (
            ("b", ends[0], ends[1]),
            ("a", ends[1], ends[0]),
        ):
            spec = _core.WireSpec()
            spec.sender = sender
            spec.receiver = receiver
            spec.receiver_unit = unit
            spec.latency_ps = link.latency.ps
            spec.baud = link.baud
            spec.word_bits = word_bits
            spec.half_stops = STOP_BITS[link.stop_bits]
            spec.parity = PARITY[link.parity]
            spec.strict = self._machines[
                self._names[receiver]
            ]._strict_peripherals  # pyright: ignore[reportPrivateUsage]
            try:
                wires.append(self._handle.add_wire(spec, sender_link, receiver_link))
            except ConfigError as error:
                if error.key != "wire":
                    raise
                key = f"links[{index}].{side}"
                end = f"{self._names[receiver]}.{unit}"
                raise ConfigError(
                    f"{key}: {end} is not {error.expected}",
                    file=error.file,
                    key=key,
                    expected=error.expected,
                ) from error
        return LinkWires(
            (
                f"{self._names[ends[0][0]]}.{ends[0][2]}",
                f"{self._names[ends[1][0]]}.{ends[1][2]}",
            ),
            (wires[0], wires[1]),
            self._handle.add_link(wires[0], wires[1]),
        )

    def _mark_linked(self) -> list[tuple[UartPorts, str]]:
        """Mark each linked UART on its member's ports, so its stream and pty refuse, and
        return the marks for `unmark`."""
        marked: list[tuple[UartPorts, str]] = []
        for wired in self._media:
            match wired:
                case LinkWires():
                    for end in wired.ends:
                        name, _, unit = end.partition(".")
                        ports = self._machines[name]._ports  # pyright: ignore[reportPrivateUsage]
                        ports.linked.add(unit)
                        marked.append((ports, unit))
                case SpiWired() | I2CWired():
                    pass
        return marked

    def _end(
        self, index: int, side: str, end: str, used: set[tuple[str, str]]
    ) -> tuple[int, _core.UartQueue, str]:
        key = f"links[{index}].{side}"
        name, dot, unit = end.partition(".")
        machine = self._machines.get(name)
        if not dot or machine is None or not unit:
            raise ConfigError(
                f"{key}: {end!r} names no member UART", key=key, expected="'<member>.<UART>'"
            )
        ports = machine._ports  # pyright: ignore[reportPrivateUsage]
        try:
            native = ports.link(unit)
        except Exception as error:
            if isinstance(error, ConfigError) and error.key.startswith("devices."):
                raise
            raise ConfigError(
                f"{key}: {end!r} is not a UART of {name}: {error}",
                key=key,
                expected="a UART of the member",
            ) from error
        serving = ports.serving(unit)
        if (name, serving) in used:
            raise ConfigError(
                f"{key}: {name}.{serving} is in two links", key=key, expected="a free UART"
            )
        if serving in ports.bridges:
            raise ConfigError(
                f"{key}: {name}.{serving} is bridged to a pty", key=key, expected="a free UART"
            )
        if not native.cts_settled_ready():
            raise ConfigError(
                f"{key}: {name}.{serving} has its CTS input not ready or a set_cts change"
                " pending, which a link could never release",
                key=key,
                expected="a UART whose CTS input is ready, with no change pending",
            )
        used.add((name, serving))
        return self._index[name], native, serving

    @property
    def members(self) -> Mapping[str, Machine]:
        """The members by name, in member order."""
        return dict(self._machines)

    @property
    def quantum(self) -> VirtualDuration:
        """The quantum Q, the smallest link latency: members meet every Q of system time."""
        return VirtualDuration(self._handle.quantum_ps())

    @property
    def time(self) -> VirtualTime:
        """The first barrier not exchanged yet, system time. Bookkeeping: it depends on the
        quantum, results do not. Members stand at their own times, `time_of`.

        Raises:
            MachineRunning: The system runs.
        """
        self._require_stopped()
        return VirtualTime(self._handle.pending_barrier_ps())

    def to_local(self, member: str | Machine, time: VirtualTime) -> VirtualTime:
        """The local time of `member`, its `Machine.time` frame, at system time `time`: what a
        member's `at=` takes, which counts in its own local time.

            await c.write((c.ref.mem.u32[x], 5), at=system.to_local("c", t))

        The member's base, its system time minus its local time, is fixed at construction and
        moved by a reset of the member. Allowed while the system runs, from any thread, a
        member's callbacks included, such as an intercept converting its own `Machine.time`.
        A reset under `on_member_reset="reset"` moves the base mid-run, so a call during it
        may use the base before or after the reset.

        Raises:
            KeyError: `member` is no member of this system.
            TypeError: `time` is no VirtualTime.
            ValueError: `time` lies before the member's local time 0, its last reset.
            EmulationError: The system was closed.
        """
        base = self._base_of(member, time)
        local = time.ps - base
        if local < 0:
            raise ValueError(f"{time} is before the last reset of {self._name_of(member)}")
        return VirtualTime(local)

    def to_system(self, member: str | Machine, time: VirtualTime) -> VirtualTime:
        """The system time at local time `time` of `member`: the inverse of `to_local`, for a
        member's `Machine.time`, `Stop.time`, `Readout.time` or a stream frame's `at`.

        Raises:
            KeyError: `member` is no member of this system.
            TypeError: `time` is no VirtualTime.
            ValueError: The result lies before system time 0.
            EmulationError: The system was closed.
        """
        base = self._base_of(member, time)
        system_ps = time.ps + base
        if system_ps < 0:
            raise ValueError(
                f"local time {time} of {self._name_of(member)} is before system time 0"
            )
        return VirtualTime(system_ps)

    def _name_of(self, member: str | Machine) -> str:
        name = member if isinstance(member, str) else member.name
        if name not in self._index or (
            not isinstance(member, str) and self._machines[name] is not member
        ):
            raise KeyError(f"{member!r} is no member of {self!r}")
        return name

    def _base_of(self, member: str | Machine, time: VirtualTime) -> int:
        index = self._index[self._name_of(member)]
        if not isinstance(cast(object, time), VirtualTime):
            raise TypeError(f"time must be a VirtualTime, not {type(time).__name__}")
        if self._closed:
            raise EmulationError("the linked system was closed")
        return self._handle.base_of_ps(index)

    def time_of(self, member: str) -> VirtualTime:
        """System time of `member`, its local time plus its base. After a member stop at
        system time P, a member that runs a goal and sleeps below P stands at P.

        Raises:
            KeyError: No such member.
            MachineRunning: The system runs.
        """
        index = self._index[member]
        self._require_stopped()
        return VirtualTime(self._handle.time_of_ps(index))

    @overload
    def tap(self, end: str, /) -> UartTap: ...

    @overload
    def tap[T: UartTap | SpiTap | I2CTap](self, end: str, kind: type[T], /) -> T: ...

    def tap(
        self, end: str, kind: type[UartTap | SpiTap | I2CTap] | None = None, /
    ) -> UartTap | SpiTap | I2CTap:
        """The tap of the link or bus with end `end`, `"<member>.<UART>"`, `"<member>.<SPI>"`
        or `"<member>.<I2C>"`, any end or an alias of its peripheral: the same tap for every end.
        `tap(end)` gives the `UartTap` of a `UartLink` end, `tap(end, SpiTap)` the `SpiTap` of an
        `SpiBus` end, `tap(end, I2CTap)` the `I2CTap` of an `I2CBus` end. It stays readable
        after `close()`.

        Args:
            end: A link end.
            kind: `UartTap`, `SpiTap` or `I2CTap`, the class of the tap the end has. Static
                checkers type the result by it, and the call raises TypeError for another class.

        Raises:
            ValueError: No link has the end `end`.
            TypeError: The tap of `end` is no `kind`, or no `UartTap` when `kind` is None.
        """
        named = self._end_name(end)
        for index, wired in enumerate(self._media):
            if named not in wired.ends:
                continue
            tap = self._taps.get(index)
            if tap is None:
                match wired:
                    case LinkWires():
                        tap = UartTap(self, wired)
                    case SpiWired():
                        tap = SpiTap(self, wired)
                    case I2CWired():
                        tap = I2CTap(self, wired)
                self._taps[index] = tap
            if kind is None and not isinstance(tap, UartTap):
                raise TypeError(f"{end!r} has {named_kind(type(tap))}, pass {type(tap).__name__}")
            if kind is not None and not isinstance(tap, kind):
                raise TypeError(f"{end!r} has {named_kind(type(tap))}, not {named_kind(kind)}")
            return tap
        raise ValueError(f"{end!r} is no end of a link of {self!r}")

    def _end_name(self, end: object) -> str | None:
        if not isinstance(end, str):
            return None
        name, _, unit = end.partition(".")
        machine = self._machines.get(name)
        if machine is None or not unit:
            return None
        return f"{name}.{machine._ports.serving(unit)}"  # pyright: ignore[reportPrivateUsage]

    async def run(
        self, *, for_: VirtualDuration | None = None, until: VirtualTime | None = None
    ) -> SystemStop:
        """Run every member's core that is not halted to system time `until`, or `for_` past
        the last target. A member `halt()` froze stays halted until its next goal or reset.

        `for_` counts from the target of the previous TIME stop, else from the largest offset,
        the latest member's system time at construction, so ten `run(for_=ms(10))` equal one
        `run(for_=ms(100))`. Leaving a free run, `halt()` or the exit of `running()`, moves the
        target to the latest member system time at the halt point, and `for_` counts from
        there. A member stop never moves the target. Each member stops at the first block
        boundary at or after the target, an idle or halted one exactly at it.
        A member stop on the way, FAULT, a breakpoint or a reset under `on_member_reset="stop"`,
        ends the run there: the member waits at its stop, a halted member and a member asleep
        below it stand at it, the others where the run left them, a position that depends on
        the quantum.
        The next `run` releases it halted: its core executes nothing in system runs until its
        next goal or reset. A member released from its own goal's stop runs on from that stop.

        A run pauses IDLE once every member sleeps with nothing due and every link is empty. A
        `line="break"` cut of a link, `UartTap.cut`, makes its hold and release due: the pause
        then comes only after its release and the receiver's IDLE after it. Members asleep
        below the IDLE point move on to it executing nothing, so input that lands on the way,
        such as a pty byte, is taken at the IDLE point when the system runs again.

        Each member's `last_stop` becomes its stop in the result's `stops`, None for a member a
        member stop left where it stood, and None for every member when the run ends without a
        result, cancelled or raising.

        Cancelling the awaiting task pauses the system at its next barrier.

        Raises:
            TypeError: Neither or both of `for_` and `until`, or a value of another type.
            ValueError: `for_` negative, or `until` before the target, the last TIME stop or
                free run halt.
            MachineBusy: The system runs.
            EmulationError: The system was closed, or stopped on an error before.
            BaseException: The error that stopped the system, a link error or a member's
                handler error, of its own type. An error a member raised carries the note
                "raised by member <name> at system time <t>".
        """
        check_target(for_, until)
        self._require_usable()
        await self._settled()
        self._refuse_run()
        target = self._target_of(for_, until)
        self._system_run = True
        try:
            return await self._run_to(target)
        finally:
            self._system_run = False

    async def _run_to(self, target: int) -> SystemStop:
        self._release_undecided()
        self._set_last_stops({})
        stop = self._system_stop(await self._resume(target), target)
        self._set_last_stops(stop.stops)
        return stop

    def _set_last_stops(self, stops: Mapping[str, Stop]) -> None:
        """Each member's `last_stop` after a system run: its stop in `stops`, None for a member
        the run left where it stood."""
        for name, machine in self._machines.items():
            machine._last_stop = stops.get(name)  # pyright: ignore[reportPrivateUsage]

    async def wait_for(
        self,
        predicate: Callable[[System], bool],
        *,
        every: VirtualDuration,
        for_: VirtualDuration | None = None,
    ) -> SystemStop:
        """Run every member's core that is not halted until `predicate(system)` holds at a
        check point.

        The check points are system times `base + k * every`, k from 1, where `base` is the
        target of the previous TIME stop or of the last free run's halt, else the largest offset,
        as for `run(for_=)`. At each one the system makes a TIME stop, every member parked at
        it, and `predicate` runs on the caller's thread with sync access to every member. The
        stop is the first check point where it holds, whatever the quantum, the slicing or the
        wall timing: the predicate is never asked between check points. Each check point is a
        TIME target, so a later `run(for_=)` or `wait_for` counts from the stop.

        With `for_`, the wait ends at `base + for_` with a TIME stop if `predicate` held at no
        check point before it, and is not asked there. A member stop or an IDLE pause on the way
        ends the wait as it ends `run`. Each member's `last_stop` is its stop of the last run,
        as after `run`: the TIME stop of the last check point, also when `predicate` raises.

        Raises:
            TypeError: `every` or `for_` is no VirtualDuration.
            ValueError: `every` not above 0, or `for_` negative.
            MachineBusy: The system runs, runs freely, its `running()` included, or a member has
                a goal pending.
            EmulationError: The system was closed, or stopped on an error before.
            BaseException: What `predicate` raised, or the error that stopped the system.

        Returns:
            USER at the check point where `predicate` held, each member's stop a TIME stop
            there. TIME at `base + for_`. A member stop or IDLE as `run` returns them.
        """
        check_every(every, for_)
        self._require_usable()
        await self._settled()
        self._refuse_run()
        base = self._origin if self._target is None else self._target
        deadline = None if for_ is None else base + for_.ps
        self._system_run = True
        try:
            point = base
            while True:
                point += every.ps
                if deadline is not None and point >= deadline:
                    return await self._run_to(deadline)
                stop = await self._run_to(point)
                if stop.reason is not StopReason.TIME or stop.member is not None:
                    return stop
                if predicate(self):
                    return replace(stop, reason=StopReason.USER)
        finally:
            self._system_run = False

    def start(self, *, realtime: bool = False) -> None:
        """Run every member's core until `halt()`, a free run of the system.

        Every member runs as inside its own `running()`, all started together at their
        positions, on the system's clock. A member stop, FAULT, a breakpoint or a reset under
        `on_member_reset="stop"`, ends that member's run: it is halted from its stop on, the
        others go on, and `halt()` raises it, and that stop becomes its `last_stop`. Every
        member's `last_stop` is None from the start on, until a member stop or one of its waits
        gives it one. `halt()` moves the TIME target to the latest member system time, the base
        of the next `run(for_=)` or `wait_for(for_=)`. Unpaced, when every member sleeps with
        nothing due the system sleeps until a command, a stamp, an injection, a cut or a pty
        byte wakes a member. A `line="break"` cut ahead counts as due until its release and the
        receiver's IDLE after it, `UartTap.cut`. Paced with `realtime`, system time follows the
        wall clock also while nothing is due.
        Inside, a member's `wait_for`, stream reads and `elapse` wait on the free run as inside
        its own `running()`, and return the stop that ended its run once it ended. A member's
        own `running()`, `system.run` and `system.start` raise MachineBusy.

        The members start at the event loop's next turn: a member wait called before the
        caller's next await starts exactly at the free run's start, a later one at a point
        that depends on wall timing. Call it from a coroutine: the system follows its pauses on
        the running event loop.

        Args:
            realtime: Pace the free run on wall time, the host's monotonic clock. The members
                run whole windows while the wall clock is past each window's end and sleep once
                per 10 ms slice. System time runs ahead of wall time by at most the block or idle
                step that crosses a window's end, under 512 instruction times of the
                slowest-clocked member, and lags it by up to one slice plus one quantum plus the
                host time of one window. Slower than wall time, held back by the slowest member
                to emulate, the system runs flat out, and time lost beyond one slice is not made
                up. A pty byte, a command or a wait wakes the members, and input is taken at the
                next window the wall clock allows. With every member asleep, system time still
                follows the wall clock, and host input to a sleeping or halted member, such as
                a pty byte or a command without `at=`, lands at the last completed barrier.
                A paced free run that follows another, with no unpaced run or `restore` between,
                keeps the wall clock of the one before and counts the wall time spent stopped as
                lag, of which it keeps one slice: it starts up to one slice behind the wall clock
                and runs its first window and that slice flat out. Stamped input gives the same
                virtual results as unpaced.

        Raises:
            MachineBusy: The system runs, runs freely, or a member has a goal pending.
            EmulationError: The system was closed, or stopped on an error before.
            RuntimeError: No running event loop.
        """
        self._require_usable()
        loop = asyncio.get_running_loop()
        self._refuse_run()
        if self._opens:
            name = self._names[min(self._opens)]
            raise MachineBusy(f"{name} runs in its own running(): leave it first")
        self._release_undecided()
        try:
            for index in range(len(self._names)):
                goal = Goal(
                    self._handle.post_goal(
                        index, None, None, None, None, None, None, True, self._goal_cap, None
                    ),
                    None,
                    releases=True,
                )
                self._goals[index] = goal
                self._opens[index] = goal
        except BaseException:
            for index in sorted(self._opens):
                self._handle.withdraw(index)
            self._goals.clear()
            self._opens.clear()
            raise
        self._set_last_stops({})
        self._free = True
        self._realtime = realtime
        self._loop = loop
        self._ends = []
        self._free_error = None
        self._schedule_kick()

    def halt(self) -> None:
        """End the free run `start()` started. The system pauses at its next barrier, every
        member is halted where it stands, and this returns once every member parked, waiting
        with the GIL released. The TIME target becomes the latest member system time there, the
        base of the next `run(for_=)` or `wait_for(for_=)`. Where the members stand depends on
        wall timing and the quantum, as a lone machine's `halt()` lands at a wall-dependent
        boundary, and so do the member stops it reports: a stop at or before that pause is
        raised, a later one never happens. A wait of a member still pending raises
        EmulationError. A no-op when no free run is active. Paced with `realtime`, the members
        reach that barrier once the wall clock allows it, within one quantum of wall time plus
        the host time of one window.

        From a thread other than the one running the event loop that started the free run, the
        halt runs on that loop, `call_soon_threadsafe`, and this waits for it with the GIL
        released: a loop blocked on this thread deadlocks, and so does a loop stopped and never
        run or closed again. When that loop or the system closes before the halt began there,
        the halt runs here. On an open system a callback of a machine is refused first, free
        run or not, so a refused halt keeps what it would raise for the next one.

        Raises:
            EmulationError: A member's run ended on a stop during the free run: FaultError for
                FAULT, BudgetExceeded for BUDGET, EmulationError otherwise, carrying the first
                such stop by system time, the others named in its notes. Raised once.
            BaseException: The error that stopped the system during the free run, raised once.
            RuntimeError: Called from a callback of a machine, the system open.
            MachineRunning: Called inside a parked section of a machine, the system open.
        """
        if not self._closed:
            self._handle.check_caller()
        loop = self._loop
        if (
            self._free
            and loop is not None
            and not on_loop(loop)
            and not loop.is_closed()
            and self._halt_from(loop)
        ):
            return
        if self._free:
            halting = self._halting
            self._halting = True
            try:
                native = self._native
                if native is not None:
                    self._pausing = True
                    self._handle.request_pause()
                    pause = Pause.of(native.result(None))
                    if self._took(native):
                        self._paused(pause, None)
                self._end_free()
            finally:
                self._halting = halting
        self._raise_ends()

    def _halt_from(self, loop: asyncio.AbstractEventLoop) -> bool:
        """Run `halt()` on `loop` and wait for it with the GIL released: True once it ran
        there, False when `loop` or the system closed before it began, the halt then the
        caller's."""
        done: concurrent.futures.Future[None] = concurrent.futures.Future()

        def forwarded() -> None:
            if not done.set_running_or_notify_cancel():
                return
            try:
                self.halt()
            except BaseException as error:
                done.set_exception(error)
            else:
                done.set_result(None)

        try:
            loop.call_soon_threadsafe(forwarded)
        except RuntimeError:
            return False
        while not concurrent.futures.wait([done], timeout=0.05).done:
            if (loop.is_closed() or self._closed) and done.cancel():
                return False
        done.result()
        return True

    @contextlib.asynccontextmanager
    async def running(self, *, realtime: bool = False) -> AsyncGenerator[None]:
        """Run the system freely while the body awaits other things: `start()` on entry,
        `halt()` on exit, without blocking the event loop.

        Unpaced, the system sleeps as in `start()`: a `line="break"` cut ahead, `UartTap.cut`,
        keeps it awake until its release and the receiver's IDLE after it. Paced with
        `realtime`, system time follows the wall clock also while nothing is due.

        Leaving the body halts as `halt()` does, moving the TIME target to the latest member
        system time. It raises what `halt()` raises. When the body itself raises, a
        cancellation included, the body's exception wins, with a note naming what leaving the
        free run raised.

        Args:
            realtime: Pace the free run on wall time, the host's monotonic clock. The members
                run whole windows while the wall clock is past each window's end and sleep once
                per 10 ms slice. System time runs ahead of wall time by at most the block or idle
                step that crosses a window's end, under 512 instruction times of the
                slowest-clocked member, and lags it by up to one slice plus one quantum plus the
                host time of one window. Slower than wall time, held back by the slowest member
                to emulate, the system runs flat out, and time lost beyond one slice is not made
                up. A pty byte, a command or a wait wakes the members, and input is taken at the
                next window the wall clock allows. With every member asleep, system time still
                follows the wall clock, and host input to a sleeping or halted member, such as
                a pty byte or a command without `at=`, lands at the last completed barrier.
                A paced free run that follows another, with no unpaced run or `restore` between,
                keeps the wall clock of the one before and counts the wall time spent stopped as
                lag, of which it keeps one slice: it starts up to one slice behind the wall clock
                and runs its first window and that slice flat out. Stamped input gives the same
                virtual results as unpaced.

        Raises:
            MachineBusy: As `start()`.
            EmulationError: A member's run ended on a stop, as `halt()`.
            BaseException: The error that stopped the system during the free run.
        """
        self.start(realtime=realtime)
        try:
            yield
        except BaseException as error:
            try:
                await self._halt_free()
            except Exception as failed:
                error.add_note(f"leaving the system's free run raised: {failed!r}")
            raise
        await self._halt_free()

    async def _halt_free(self) -> None:
        if self._free:
            task = self._halt_task
            if task is None:
                self._halting = True
                task = asyncio.ensure_future(self._halting_free())
                if not task.done():
                    self._halt_task = task
            await asyncio.shield(task)
        self._raise_ends()

    async def _halting_free(self) -> None:
        try:
            while (flight := self._flight) is not None:
                self._pausing = True
                self._handle.request_pause()
                with contextlib.suppress(Exception):
                    await asyncio.shield(flight)
            self._end_free()
        finally:
            self._halting = False
            self._halt_task = None

    def _end_free(self) -> None:
        """Withdraw the free run's open goals, release the members its waiters left parked and
        move the target to the latest member system time."""
        self._free = False
        self._realtime = False
        opens, self._opens = self._opens, {}
        self._run_ends.clear()
        self._rebuilds.clear()
        for index in sorted(self._waits):
            self._fail_waits(index)
        for index, goal in sorted(opens.items()):
            if self._goals.get(index) is goal:
                del self._goals[index]
                goal.withdrawn = True
                if not goal.done() and not self._closed and self._failed is None:
                    self._handle.withdraw(index)
        if self._closed or self._failed is not None:
            return
        latest = max(self._handle.time_of_ps(index) for index in range(len(self._names)))
        self._target = latest if self._target is None else max(self._target, latest)
        for index in self._handle.undecided():
            if index not in self._undecided:
                self._handle.release(index, False)

    def _raise_ends(self) -> None:
        error, self._free_error = self._free_error, None
        ends, self._ends = self._ends, []
        if error is not None:
            raise error
        if not ends:
            return
        from popcorn import _machine

        index, stop = ends[0]
        name = self._names[index]
        prefix = _machine.error_prefix(self._machines[name])
        raised = _machine.stop_error(stop, "its run in the system's free run", prefix)
        for other, more in ends[1:]:
            raised.add_note(f"{self._names[other]} also stopped: {more}")
        raise raised

    def reset(self, member: str, kind: ResetKind = ResetKind.POWER_ON) -> None:
        """Reset member `member` while the system is stopped, or paused at a member goal's
        stop, as `Machine.reset` resets a lone machine: memory is kept. Its frame in flight is
        lost, frames reaching it within a link's latency after the reset are dropped, and its
        base moves to the reset's system time, so its system time runs on unchanged while its
        local time restarts at 0. A member that sleeps below the window the system runs first
        when it resumes moves there first, executing nothing, and is reset there. It is no
        longer held at a stop: a member stop or its goal's stop that left it there, or a stop
        of it the last run found and did not deliver yet, is dropped, and it runs its core on
        the next `run`, as a lone machine runs on after its reset. Without a goal it stays
        halted while other members' goals run. `member.reset()` does the same.

        Raises:
            KeyError: No such member.
            TypeError: `kind` is no ResetKind.
            ConfigError: `kind` is `ResetKind.PERIPHERAL`, which only an RCC reset bit applies.
            MachineRunning: The system runs, runs freely, or the member has a goal pending.
            EmulationError: The system was closed, or stopped on an error before.
            RuntimeError: Called from a callback of a machine.
        """
        index = self._index[member]
        if not isinstance(cast(object, kind), ResetKind):
            raise TypeError(f"kind must be a ResetKind, not {type(kind).__name__}")
        self._require_usable()
        self._require_halted("reset")
        if index in self._goals:
            raise MachineRunning(f"{member} has a goal pending: no reset before it ends")
        self._handle.reset(index, _core.ResetKind(kind.value))
        self._undecided.pop(index, None)
        self._machines[member]._last_stop = None  # pyright: ignore[reportPrivateUsage]

    def snapshot(self) -> SystemSnapshot:
        """The whole system's state while it is stopped: every member's snapshot and the
        system's own state, links included, frames in flight too.

        A member still held at a stop is released first, as the next `run` releases it: halted
        when the stop is a member stop the last run found, else a goal posted on it starts at
        that stop and a later `run` runs its core from there. The snapshot keeps which.

        Raises:
            MachineRunning: The system runs, runs freely, a member has a goal pending or runs in
                its own `running()`, or a member stop the last run found is not delivered yet:
                `run` delivers it.
            EmulationError: The system was closed, or stopped on an error before.
            RuntimeError: Called from a callback of a machine.
            SnapshotRefused: A member's device refused, see `UartDevice.snapshot`.
        """
        self._require_quiet("snapshot")
        self._handle.check_caller()
        members = {
            name: machine._snapshot()  # pyright: ignore[reportPrivateUsage]
            for name, machine in self._machines.items()
        }
        self._release_undecided()
        try:
            state = self._handle.save()
        except RuntimeError as error:
            raise MachineRunning(_UNDELIVERED) from error
        target = None if self._target is None else VirtualTime(self._target)
        return SystemSnapshot(members, state, target)

    def restore(self, snapshot: SystemSnapshot) -> None:
        """Restore a snapshot this system took, while it is stopped: the members, their bases
        and halts, the links with their frames in flight, armed edits and injections, and the
        last TIME target. A run after it equals the run that followed the snapshot. Frames
        every tap holds and members' UART frames not read yet are dropped, as
        `Machine.restore` drops them, and `UartTap.dropped` restarts at 0, as a lone
        `port.dropped` does. `snapshot.state` is checked before any member is touched. When
        restoring a member or the state still fails, every member gets its state from before
        the call back, and the first error doing so is raised from the original one. After an
        error stopped the system it clears the error, as a lone machine restores after an
        error, and the system runs again.

        Each member's `VirtualLoop` is emptied ahead of every member's state, and each
        `UartDevice.restore` runs once the whole system is restored, so its stamps count from the
        restored clock. A `DeviceBoard.watch_pin` or `watch_pin_clock` watch stays. An error from
        those raises once the restore has finished, with nothing rolled back. The snapshot of each
        member taken ahead of any change holds each device's `snapshot`, so a device that refuses
        raises here, nothing changed: such a system's restore needs that device's override, a
        quiet snapshot's too.

        Raises:
            TypeError: `snapshot` is no SystemSnapshot.
            ValueError: `snapshot` holds other members.
            ConfigError: A member's snapshot was taken by another machine, or `snapshot.state`
                is not a state this system's members and links load. Nothing was touched.
            MachineRunning: As `snapshot`, or inside `wait_for`'s predicate.
            EmulationError: The system was closed.
            RuntimeError: Called from a callback of a machine.
            SnapshotRefused: A member's device refused, see `UartDevice.snapshot`. Nothing
                was touched.
            ModelError: Once the restore has finished: a `finally` that ran as a loop was emptied
                raised, or a `UartDevice.restore` did. The first one, the others as its notes.
        """
        if not isinstance(cast(object, snapshot), SystemSnapshot):
            raise TypeError(f"snapshot must be a SystemSnapshot, not {type(snapshot).__name__}")
        failed = self._failed is not None
        self._require_quiet("restore", failed_ok=True)
        if self._system_run:
            raise MachineRunning("the linked system runs a wait_for: no restore inside it")
        if sorted(snapshot.members) != sorted(self._names):
            raise ValueError(
                f"the snapshot holds members {sorted(snapshot.members)}, not {sorted(self._names)}"
            )
        for name, machine in self._machines.items():
            machine._check_snapshot(snapshot.members[name])  # pyright: ignore[reportPrivateUsage]
        self._handle.check_caller()
        self._handle.check_state(snapshot.state)
        kept = {
            name: machine._snapshot()  # pyright: ignore[reportPrivateUsage]
            for name, machine in self._machines.items()
        }
        if not failed:
            self._release_undecided()
            try:
                self._handle.save()
            except RuntimeError as error:
                raise MachineRunning(_UNDELIVERED) from error
        errors: list[ModelError] = []
        for machine in self._machines.values():
            emptied = machine._emptied()  # pyright: ignore[reportPrivateUsage]
            if emptied is not None:
                errors.append(emptied)
        try:
            for name, machine in self._machines.items():
                member = snapshot.members[name]
                machine._restore_state(member)  # pyright: ignore[reportPrivateUsage]
            self._handle.load(snapshot.state)
        except BaseException as error:
            unrestored: BaseException | None = None
            for name, machine in self._machines.items():
                try:
                    machine._restore_state(kept[name])  # pyright: ignore[reportPrivateUsage]
                    raise_first(machine._rebuilt())  # pyright: ignore[reportPrivateUsage]
                except BaseException as failed:
                    unrestored = unrestored or failed
            if unrestored is not None:
                raise unrestored from error
            for held in errors:
                error.add_note(f"then {held}")
            raise
        self._failed = None
        self._undecided.clear()
        self._target = None if snapshot.target is None else snapshot.target.ps
        for index, wired in enumerate(self._media):
            tap = self._taps.get(index)
            if tap is not None:
                tap._discard()  # pyright: ignore[reportPrivateUsage]
                continue
            match wired:
                case LinkWires():
                    for wire in wired.wires:
                        self._handle.tap_take(wire)
                case SpiWired():
                    self._handle.spi_tap_take(wired.bus)
                case I2CWired():
                    self._handle.i2c_tap_take(wired.bus)
        for machine in self._machines.values():
            errors += machine._rebuilt()  # pyright: ignore[reportPrivateUsage]
        raise_first(errors)

    def _require_halted(self, what: str) -> None:
        if self._flight is not None or self._free or self._halting:
            raise MachineRunning(f"the linked system runs: no {what} while it runs")

    def _require_quiet(self, what: str, *, failed_ok: bool = False) -> None:
        if failed_ok and self._closed:
            raise EmulationError("the linked system was closed")
        if not failed_ok:
            self._require_usable()
        self._require_halted(what)
        if self._opens:
            name = self._names[min(self._opens)]
            raise MachineRunning(f"{name} runs in its own running(): no {what} inside it")
        if self._goals:
            name = self._names[min(self._goals)]
            raise MachineRunning(f"a goal of {name} is pending: no {what} before it ends")

    def _quiet(self) -> bool:
        """Whether `_require_quiet` would pass, without raising."""
        return not (
            self._closed
            or self._failed is not None
            or self._flight is not None
            or self._free
            or self._halting
            or self._opens
            or self._goals
        )

    def _release_undecided(self) -> None:
        """Release every member held at a stop: a member stop a system run found halts its member,
        a goal's holder lets it run on from its stop."""
        for index, holder in sorted(self._undecided.items()):
            self._handle.release(index, holder is None)
        self._undecided.clear()

    def _refuse_run(self) -> None:
        if self._free or self._halting:
            raise MachineBusy("the linked system runs freely: halt() it first")
        if self._flight is not None or self._system_run:
            raise MachineBusy("the linked system runs")
        if self._goals:
            name = self._names[min(self._goals)]
            raise MachineBusy(f"a goal of {name} is pending: await it, or cancel its task")

    def _target_of(self, for_: VirtualDuration | None, until: VirtualTime | None) -> int:
        if for_ is not None:
            base = self._origin if self._target is None else self._target
            return base + for_.ps
        assert until is not None
        if self._target is not None and until.ps < self._target:
            raise ValueError(f"until {until} is before the target {VirtualTime(self._target)}")
        return until.ps

    async def _settled(self) -> None:
        flight = self._flight
        if flight is None or not self._pausing:
            return
        with contextlib.suppress(Exception):
            await asyncio.shield(flight)

    def _launch(self, until_ps: int | None) -> asyncio.Future[Pause]:
        future = self._handle.resume(until_ps, until_ps is None and self._free and self._realtime)
        self._native = future
        flight = asyncio.ensure_future(self._flown(future, until_ps))
        if not flight.done():
            self._flight = flight
        return flight

    async def _resume(self, until_ps: int | None) -> Pause:
        flight = self._launch(until_ps)
        try:
            return await asyncio.shield(flight)
        except asyncio.CancelledError:
            if not flight.done():
                self._pausing = True
                self._handle.request_pause()
            raise

    async def _flown(self, future: _core.HostFuture, until_ps: int | None) -> Pause:
        taken = False
        try:
            try:
                pause = await awaited(future, Pause.of, cancel=False)
            except asyncio.CancelledError:
                with contextlib.suppress(EmulationError):
                    self._handle.request_pause()
                pause = Pause.of(future.result(None))
        finally:
            taken = self._took(future)
        if taken:
            self._paused(pause, until_ps)
        return pause

    def _took(self, future: _core.HostFuture) -> bool:
        """End the flight of resume `future`, False when `halt()` already did."""
        if self._native is not future:
            return False
        self._flight = None
        self._native = None
        self._pausing = False
        return True

    def _paused(self, pause: Pause, until_ps: int | None) -> None:
        if pause.reason is _core.PauseReason.system_time and until_ps is not None:
            self._target = until_ps
        elif pause.reason is _core.PauseReason.delivered and pause.member is not None:
            ended = self._goals.get(pause.member)
            if ended is not None and self._opens.get(pause.member) is ended:
                self._run_stopped(pause.member, ended)
            elif ended is not None and (ended.releases or ended.withdrawn):
                self._handle.release(pause.member, False)
            elif ended is None:
                self._undecided.setdefault(pause.member, None)
        elif pause.reason is _core.PauseReason.error:
            self._failed = pause.error
            if pause.error is not None and pause.member is not None:
                note = (
                    f"raised by member {self._names[pause.member]} at system time "
                    f"{VirtualTime(pause.at)}"
                )
                pause.error.add_note(note)
            if self._free:
                self._free_error = pause.error
        self._goals = {index: goal for index, goal in self._goals.items() if not goal.done()}
        if self._failed is None and not self._closed:
            for index in sorted(self._withdrawals):
                if index in self._goals:
                    self._handle.withdraw(index)
                    del self._goals[index]
            for index in sorted(self._rebuilds):
                self._repost(index)
            for index in sorted(self._halts):
                if index not in self._goals:
                    self._handle.release(index, True)
                    self._undecided.pop(index, None)
        else:
            for index in sorted(self._waits):
                self._fail_waits(index)
        self._withdrawals.clear()
        self._rebuilds.clear()
        self._halts.clear()
        self._schedule_kick()

    def _run_stopped(self, index: int, goal: Goal) -> None:
        """The goal of member `index`'s run stopped, at a delivery. Each wait whose own bounds
        or predicate it reached resolves with the stop, and the run goes on from there exactly
        for the others. Any other stop is a member stop: it ends the run, every wait resolves
        with it, and the member is released at it."""
        raw = goal.future.result(0.0)
        stop, at, held = held_of(raw) if goal.waits else (*reached_of(raw), 0)
        reached = reached_waits(goal.waits, stop, at, held)
        waits = self._waits.get(index, [])
        if not reached:
            self._run_ends[index] = stop
            reached = waits
            waits = []
            self._handle.release(index, self._free)
            if self._free:
                self._ends.append((index, stop))
                stopper = self._machines[self._names[index]]
                stopper._last_stop = stop  # pyright: ignore[reportPrivateUsage]
        for wait in reached:
            if not wait.future.done():
                wait.future.set_result(stop)
        self._waits[index] = [wait for wait in waits if wait not in reached]
        if index not in self._run_ends:
            self._rebuilds.add(index)
            goal.withdrawn = True

    def _fail_waits(self, index: int) -> None:
        name = self._names[index]
        for wait in self._waits.pop(index, []):
            if not wait.future.done():
                wait.future.set_exception(EmulationError(f"{name}: the run this wait was in ended"))

    def _repost(self, index: int) -> None:
        """Give member `index`'s run a goal serving its current waits, or a plain open goal for
        none, from where it stands: withdraw a goal still running, re-issue at a delivered stop."""
        current = self._opens.get(index)
        if current is None or index in self._run_ends:
            return
        if self._goals.get(index) is current:
            del self._goals[index]
            if not current.done():
                self._handle.withdraw(index)
        waits = tuple(self._waits.get(index, ()))
        executed = self._handle.executed_of(index) if waits else 0
        for wait in waits:
            if wait.from_executed is None:
                wait.from_executed = executed
            if wait.until_ps is None and wait.for_ps is not None:
                wait.until_ps = self._handle.time_of_ps(index) + wait.for_ps
            elif wait.until_ps is None and wait.deadline_ps is not None:
                machine = self._machines[self._names[index]]
                base = self._handle.time_of_ps(index) - machine.time.ps
                wait.until_ps = base + wait.deadline_ps
        if waits:
            untils = list(dict.fromkeys(w.until for w in waits if w.until is not None))
            future = self._handle.post_waits(
                index,
                untils,
                [
                    until
                    for until in untils
                    if any(w.until == until and w.from_executed != executed for w in waits)
                ],
                min((w.until_ps for w in waits if w.until_ps is not None), default=None),
                [wait.gate for wait in waits],
                [wait.stop_when for wait in waits],
                self._goal_cap,
            )
            goal = Goal(future, None, waits=waits)
        else:
            future = self._handle.post_goal(
                index, None, None, None, None, None, None, True, self._goal_cap, None
            )
            goal = Goal(future, None, releases=True)
        self._undecided.pop(index, None)
        self._opens[index] = goal
        self._goals[index] = goal

    def _rebuild(self, index: int) -> None:
        """Re-post member `index`'s run goal for its current waits: at once while paused, else
        at the pause requested now."""
        if self._flight is None:
            self._repost(index)
            self._schedule_kick()
            return
        current = self._opens.get(index)
        if current is not None:
            current.withdrawn = True
        self._rebuilds.add(index)
        self._pausing = True
        self._handle.request_pause()

    def _schedule_kick(self) -> None:
        """Kick at the loop's next turn, once: goals posted in the same turn start together."""
        if self._kicking:
            return
        try:
            loop = asyncio.get_running_loop()
        except RuntimeError:
            return
        self._kicking = True
        loop.call_soon(self._kicked)

    def _kicked(self) -> None:
        self._kicking = False
        self._kick()

    def _kick(self) -> None:
        """Resume the system for the pending goals once every delivered member is decided and
        no goal waits to be admitted."""
        if self._closed or self._failed is not None or self._flight is not None:
            return
        if self._admitting or self._halting:
            return
        if not self._goals or self._handle.undecided():
            return
        self._launch(None)

    async def _goal(
        self,
        machine: Machine,
        *,
        until: int | None = None,
        budget: int | None = None,
        exact: int | None = None,
        for_: VirtualDuration | None = None,
        deadline: VirtualTime | None = None,
        stop_when: Callable[[], bool] | None = None,
        gate: _core.Predicate | None = None,
        run: bool = False,
        returning: Callable[[], tuple[int, int]] | None = None,
    ) -> Stop:
        """Run a goal of member `machine`, parked at its stop once delivered: see the class.
        Inside the member's own `running()` it joins the run instead, `_join`, except a `run`,
        refused there as on a lone machine's free run. `returning` resolves a frame-return
        target, `(return address, sp)`, once the member is parked, right before the post."""
        index = self._index[machine.name]
        if index in self._opens:
            if run:
                raise MachineBusy(f"{machine.name} runs in its running(): no run inside it")
            return await self._join(
                index,
                machine,
                until=until,
                exact=exact,
                for_=for_,
                deadline=deadline,
                stop_when=stop_when,
                gate=gate,
            )
        return await self._reached(
            index,
            await self._post(
                index,
                machine,
                until=until,
                budget=budget,
                exact=exact,
                for_=for_,
                deadline=deadline,
                stop_when=stop_when,
                gate=gate,
                open_=False,
                returning=returning,
            ),
        )

    async def _post(
        self,
        index: int,
        machine: Machine,
        *,
        until: int | None,
        budget: int | None,
        exact: int | None,
        for_: VirtualDuration | None,
        deadline: VirtualTime | None,
        stop_when: Callable[[], bool] | None,
        gate: _core.Predicate | None,
        open_: bool,
        releases: bool = False,
        returning: Callable[[], tuple[int, int]] | None = None,
    ) -> Goal:
        self._admitting += 1
        try:
            return await self._admit(
                index,
                machine,
                until=until,
                budget=budget,
                exact=exact,
                for_=for_,
                deadline=deadline,
                stop_when=stop_when,
                gate=gate,
                open_=open_,
                releases=releases,
                returning=returning,
            )
        finally:
            self._admitting -= 1
            self._schedule_kick()

    async def _admit(
        self,
        index: int,
        machine: Machine,
        *,
        until: int | None,
        budget: int | None,
        exact: int | None,
        for_: VirtualDuration | None,
        deadline: VirtualTime | None,
        stop_when: Callable[[], bool] | None,
        gate: _core.Predicate | None,
        open_: bool,
        releases: bool,
        returning: Callable[[], tuple[int, int]] | None,
    ) -> Goal:
        self._require_usable()
        if index not in self._withdrawals:
            self._refuse_goal(index)
        while (flight := self._flight) is not None:
            self._pausing = True
            self._handle.request_pause()
            with contextlib.suppress(Exception):
                await asyncio.shield(flight)
            self._require_usable()
            self._refuse_goal(index)
        until_return = None if returning is None else returning()
        task = asyncio.current_task()
        until_ps: int | None = None
        if for_ is not None:
            until_ps = self._handle.time_of_ps(index) + for_.ps
        elif deadline is not None:
            base = self._handle.time_of_ps(index) - machine.time.ps
            until_ps = base + deadline.ps
        future = self._handle.post_goal(
            index,
            until,
            budget,
            exact,
            until_ps,
            stop_when,
            gate,
            open_,
            self._goal_cap,
            until_return,
        )
        self._undecided.pop(index, None)
        goal = Goal(future, task, releases)
        self._goals[index] = goal
        self._schedule_kick()
        return goal

    async def _open_goal(self, machine: Machine) -> None:
        """Start an open goal on member `machine`, for its `running()`, kept by the system so no
        frame of the body holds its future."""
        if self._free:
            raise MachineBusy(
                f"the linked system runs freely: {machine.name} runs in the system's running()"
            )
        index = self._index[machine.name]
        self._opens[index] = await self._post(
            index,
            machine,
            until=None,
            budget=None,
            exact=None,
            for_=None,
            deadline=None,
            stop_when=None,
            gate=None,
            open_=True,
            releases=True,
        )

    async def _join(
        self,
        index: int,
        machine: Machine,
        *,
        until: int | None,
        exact: int | None,
        for_: VirtualDuration | None,
        deadline: VirtualTime | None,
        stop_when: Callable[[], bool] | None,
        gate: _core.Predicate | None,
    ) -> Stop:
        """A wait of a member inside its own run, `running()`: it joins the run's goal, which
        stops for any of its waits, each resolving at its own stop as a lone machine's free run
        waiters do, while the run goes on exactly from each stop for the others. A member stop
        ends the run and every wait with it, and later waits return it. Where a wait starts
        depends on wall timing, as on a lone machine, unless the run's goal has not started yet.
        Budgets do not apply inside a run, as on a lone machine's free run."""
        self._require_usable()
        ended = self._run_ends.get(index)
        if ended is not None:
            return ended
        if self._halting:
            raise EmulationError(f"{machine.name}: the run this wait was in ended")
        if exact is not None:
            raise MachineBusy(f"{machine.name} runs in its running(): no step inside it")
        waits = self._waits.setdefault(index, [])
        wait = Wait(
            until,
            None if for_ is None else for_.ps,
            None if deadline is None else deadline.ps,
            gate,
            stop_when,
            asyncio.get_running_loop().create_future(),
        )
        waits.append(wait)
        self._rebuild(index)
        future = wait.future
        del wait
        try:
            return await future
        except asyncio.CancelledError:
            if not future.done() or future.cancelled():
                kept = self._waits.get(index)
                if kept is not None and self._opens.get(index) is not None:
                    self._waits[index] = [w for w in kept if w.future is not future]
                    self._rebuild(index)
            raise
        finally:
            del future

    async def _close_open(self, machine: Machine) -> Stop | None:
        """End the run of member `machine`: its pending waits raise EmulationError, its goal is
        withdrawn at the next pause, and the member stop that ended the run, if one did, is
        returned, the member released at it."""
        index = self._index[machine.name]
        goal = self._opens.pop(index)
        goal.withdrawn = True
        self._fail_waits(index)
        ended = self._run_ends.pop(index, None)
        if ended is not None:
            return ended
        if not goal.done():
            self._withdraw(index, goal)
        future, waits = goal.future, goal.waits
        if self._goals.get(index) is goal and goal.done():
            if self._flight is None:
                del self._goals[index]
            else:
                self._withdrawals.add(index)
        del goal
        try:
            raw = await awaited(future, lambda raw: raw, cancel=False)
        except Exception:
            del future
            await self._landed()
            if self._failed is not None or self._closed:
                raise
            return None
        del future
        await self._landed()
        stop, at, held = held_of(raw) if waits else (*reached_of(raw), 0)
        return None if reached_waits(waits, stop, at, held) else stop

    def _refuse_goal(self, index: int) -> None:
        if self._system_run:
            raise MachineBusy("the linked system runs a system run: await it first")
        if self._halting:
            raise MachineBusy("the linked system's free run is halting")
        if index in self._goals:
            raise MachineBusy(f"{self._names[index]} has a goal pending: one goal per member")

    async def _reached(self, index: int, goal: Goal) -> Stop:
        future, task = goal.future, goal.task
        try:
            stop, _ = await awaited(future, reached_of, cancel=False)
            await self._landed()
        except asyncio.CancelledError:
            self._withdraw(index, goal)
            del goal, future
            raise
        except BaseException:
            del goal, future
            await self._landed()
            raise
        del future
        if self._goals.get(index) is goal:
            del self._goals[index]
        del goal
        self._undecided[index] = task
        if task is not None:
            task.add_done_callback(lambda _: self._release(index, task))
            asyncio.get_running_loop().call_later(_WATCHDOG, self._watchdog, index, task, stop)
        return stop

    async def _landed(self) -> None:
        """Wait for the flight whose pause delivered a goal, so its bookkeeping is done."""
        flight = self._flight
        if flight is not None:
            with contextlib.suppress(Exception):
                await asyncio.shield(flight)

    def _withdraw(self, index: int, goal: Goal) -> None:
        """Withdraw `goal` of member `index`, its task cancelled. A goal already delivered is
        released instead, at once while paused, else by the pause that delivers it."""
        goal.withdrawn = True
        if self._closed or self._failed is not None:
            return
        if self._flight is not None:
            if self._goals.get(index) is goal and not goal.done():
                self._withdrawals.add(index)
                self._pausing = True
                self._handle.request_pause()
            return
        if self._goals.get(index) is goal:
            del self._goals[index]
            if not goal.done():
                self._handle.withdraw(index)
        if goal.done() and index not in self._undecided and index in self._handle.undecided():
            self._handle.release(index, False)
        self._schedule_kick()

    def _release(self, index: int, owner: asyncio.Task[object] | None) -> None:
        """Release member `index`, parked at its goal's stop, when `owner` still holds it, None
        for any holder. It runs on from its stop in later system runs."""
        if index not in self._undecided:
            return
        if owner is not None and self._undecided[index] is not owner:
            return
        del self._undecided[index]
        if self._closed or self._failed is not None:
            return
        if index in self._handle.undecided():
            self._handle.release(index, False)
        self._schedule_kick()

    def _before_await(self, future: _core.HostFuture) -> None:
        if not self._undecided:
            return
        task = asyncio.current_task()
        if task is None:
            return
        owner = future.owner()
        for index, holder in list(self._undecided.items()):
            if holder is task and owner != self._tokens[index]:
                self._release(index, task)

    def _halt_member(self, machine: Machine) -> None:
        """`Machine.halt()` on a member: halt it where it stands, released from its goal's stop."""
        index = self._index[machine.name]
        if self._free:
            raise MachineBusy(f"the linked system runs freely: halt the system, not {machine.name}")
        if self._system_run:
            raise MachineBusy(f"the linked system runs a system run: halt {machine.name} after it")
        if index in self._goals:
            raise MachineBusy(f"{machine.name} has a goal pending: cancel its task")
        if self._closed or self._failed is not None:
            self._undecided.pop(index, None)
            return
        if self._flight is not None:
            self._halts.add(index)
            return
        self._handle.release(index, True)
        self._undecided.pop(index, None)
        self._schedule_kick()

    def _watchdog(self, index: int, task: asyncio.Task[object], stop: Stop) -> None:
        if self._closed or self._undecided.get(index) is not task:
            return
        key = (index, id(task))
        if key in self._warned:
            return
        self._warned.add(key)
        _LOG.warning(
            "%s waits at its goal's stop %s for %.0f s: the system waits for task %s to finish,"
            " await a popcorn future of another machine or call %s.halt()",
            self._names[index],
            stop,
            _WATCHDOG,
            task.get_name(),
            self._names[index],
        )

    def _system_stop(self, pause: Pause, target: int) -> SystemStop:
        reason = pause.reason
        if reason is _core.PauseReason.error:
            assert pause.error is not None
            raise pause.error
        if reason is _core.PauseReason.closed:
            raise EmulationError("the linked system was closed")
        if reason is _core.PauseReason.delivered and pause.member is not None:
            name = self._names[pause.member]
            return SystemStop(
                pause.stop.reason, name, pause.stop, VirtualTime(pause.at), {name: pause.stop}
            )
        if reason is _core.PauseReason.idle:
            return SystemStop(
                StopReason.IDLE, None, None, VirtualTime(pause.at), self._stops(StopReason.IDLE)
            )
        if reason is _core.PauseReason.requested:
            return SystemStop(
                StopReason.USER, None, None, VirtualTime(pause.at), self._stops(StopReason.USER)
            )
        return SystemStop(
            StopReason.TIME, None, None, VirtualTime(target), self._stops(StopReason.TIME)
        )

    def _stops(self, reason: StopReason) -> dict[str, Stop]:
        stops: dict[str, Stop] = {}
        for name, machine in self._machines.items():
            pc = machine.pc
            stops[name] = Stop(
                reason=reason,
                pc=pc,
                location=machine.locate(pc),
                instructions=machine.instructions,
                time=machine.time,
                resets=machine._handle.resets(),  # pyright: ignore[reportPrivateUsage]
            )
        return stops

    def close(self) -> None:
        """End the system: stop it at its last pause point, unlink the members and give their
        UARTs back. The members then run alone, each at its own time. Idempotent.

        Raises:
            RuntimeError: Called from a callback of a machine.
        """
        if self._closed:
            return
        self._handle.check_caller()
        self._closed = True
        self._free = False
        self._realtime = False
        if self._flight is None and self._failed is None:
            with contextlib.suppress(RuntimeError):
                self._handle.finish()
        self._handle.close()
        self._unlink()
        for machine in self._machines.values():
            machine._system = None  # pyright: ignore[reportPrivateUsage]

    async def _teardown(self) -> None:
        """Halt a free run, raising what `halt()` raises, then close and wait for the last
        flight to take the closed pause, so nothing on the loop holds the system after."""
        try:
            await self._halt_free()
        finally:
            self.close()
            while (flight := self._flight) is not None and not flight.done():
                with contextlib.suppress(Exception):
                    await asyncio.shield(flight)

    def __enter__(self) -> System:
        return self

    def __exit__(
        self,
        kind: type[BaseException] | None,
        error: BaseException | None,
        traceback: TracebackType | None,
    ) -> None:
        self.close()

    def _require_usable(self) -> None:
        if self._closed:
            raise EmulationError("the linked system was closed")
        if self._failed is not None:
            raise EmulationError(
                f"the linked system stopped on an error: {self._failed!r}"
            ) from self._failed

    def _require_stopped(self) -> None:
        if self._flight is not None:
            raise MachineRunning("the linked system runs")

    @override
    def __repr__(self) -> str:
        return f"System({', '.join(self._names)})"
