"""`Machine.start(realtime=True)`, `Machine.running(realtime=True)`, `System.start(realtime=True)`
and `System.running(realtime=True)`: a free run paced on wall time, the host's monotonic clock.

No case bounds wall time from above: load makes emulated time slower, never faster. The cases
compare virtual results, read the private `paced()` accessor, or bound emulated time by the wall
time that passed.
"""

from __future__ import annotations

import asyncio
import time
from typing import Any, cast

import popcorn
import pytest
from popcorn import MachineBusy, StopReason, System, UartLink
from popcorn.units import VirtualTime, ms, us

from .conftest import BOARD_ELF, Machines
from .linked import Build, Ticker, at, in_flight, logged, member, past_done, ticker, to
from .test_pty import client

SLICE = ms(10)
AIRCR = 0xE000_ED0C
SYSRESETREQ = 0x05FA_0004
SRAM = 0x2000_8000
UNWRITTEN = 0x5A5A_A5A5


def paced(m: popcorn.Machine) -> bool:
    return m._handle.paced()  # pyright: ignore[reportPrivateUsage]


def system_paced(system: System) -> bool:
    return system._handle.paced()  # pyright: ignore[reportPrivateUsage]


def session_open(m: popcorn.Machine) -> bool:
    return m._handle.session_open()  # pyright: ignore[reportPrivateUsage]


class Never:
    def ready(self, machine: popcorn.Machine) -> bool:
        return False


@pytest.mark.parametrize("realtime", [None, False], ids=["default", "explicit"])
def test_a_free_run_is_unpaced_unless_asked(machines: Machines, realtime: bool | None) -> None:
    m = machines()

    async def body() -> bool:
        if realtime is None:
            async with m.running():
                await m.elapse(us(100))
                return paced(m)
        async with m.running(realtime=realtime):
            await m.elapse(us(100))
            return paced(m)

    assert not paced(m)
    assert asyncio.run(body()) is False


def test_a_paced_free_run_reads_paced_until_it_ends(machines: Machines) -> None:
    m = machines()

    async def left_normally() -> bool:
        async with m.running(realtime=True):
            await m.elapse(us(100))
            return paced(m)

    async def left_raising() -> bool:
        inside = False
        with pytest.raises(KeyError):
            async with m.running(realtime=True):
                await m.elapse(us(100))
                inside = paced(m)
                raise KeyError("body")
        return inside

    async def halted() -> bool:
        m.start(realtime=True)
        await m.elapse(us(100))
        inside = paced(m)
        m.halt()
        return inside

    assert asyncio.run(left_normally()) is True
    assert not paced(m)
    assert asyncio.run(left_raising()) is True
    assert not paced(m)
    assert asyncio.run(halted()) is True
    assert not paced(m)


def test_a_paced_free_run_that_ended_by_itself_reads_unpaced(machines: Machines) -> None:
    m = machines("bkpt")

    async def body() -> tuple[popcorn.Stop, bool, bool]:
        m.start(realtime=True)
        stop = await m.wait_for(Never())
        return stop, paced(m), session_open(m)

    stop, inside, open_session = asyncio.run(body())
    assert stop.reason is StopReason.USER
    assert open_session
    assert not inside
    with pytest.raises(popcorn.EmulationError):
        m.halt()
    assert not paced(m)


def test_paced_emulated_time_stays_within_two_slices_of_wall_time(machines: Machines) -> None:
    m = machines()

    async def body() -> tuple[int, int, float]:
        async with m.running(realtime=True):
            w0 = time.monotonic()
            v0 = await m.now()
            await asyncio.sleep(0.3)
            v1 = await m.now()
            w1 = time.monotonic()
        return v0.ps, v1.ps, w1 - w0

    v0, v1, wall = asyncio.run(body())
    assert v1 > v0
    assert v1 - v0 <= round(wall * 1e12) + 2 * SLICE.ps


def test_a_paced_elapse_takes_at_least_its_duration_less_one_slice(machines: Machines) -> None:
    m = machines()

    async def body() -> float:
        async with m.running(realtime=True):
            started = time.monotonic()
            await m.elapse(ms(100))
            return time.monotonic() - started

    assert asyncio.run(body()) >= 0.085


def echoed_frames(u575: popcorn.PartDescription, realtime: bool) -> tuple[tuple[int, int], ...]:
    m = popcorn.Machine(u575, image=popcorn.Image.elf(BOARD_ELF))
    m.reset()
    assert asyncio.run(m.run(until="ready", budget=1_000_000)).reason is StopReason.ADDRESS
    port = m.periph.USART1.port
    start = m.time
    written = [
        port.write(data, at=start + ms(at)) for data, at in ((b"ab", 5), (b"cd", 20), (b"ef", 35))
    ]

    async def body() -> tuple[tuple[int, int], ...]:
        async with m.running(realtime=realtime):
            await m.elapse(ms(50))
        for write in written:
            await write
        frames = await port.read_frames(port.available)
        return tuple((frame.data, frame.at.ps) for frame in frames)

    return asyncio.run(body())


def test_paced_and_unpaced_free_runs_give_the_same_stamped_outputs(
    u575: popcorn.PartDescription,
) -> None:
    """Only stamped outputs compare: where a free run stops depends on wall time in both modes."""
    unpaced = echoed_frames(u575, realtime=False)
    assert len(unpaced) == 6
    assert echoed_frames(u575, realtime=True) == unpaced


def test_a_host_tool_talks_to_a_paced_firmware_through_the_pty(board: popcorn.Machine) -> None:
    async def body() -> bytes:
        path = board.board.pty("USART1")
        async with board.running(realtime=True):
            return await asyncio.to_thread(client, path, b"ping\n")

    assert asyncio.run(body()) == b"ping\n"


def test_a_paced_free_run_goes_on_across_a_firmware_reset(machines: Machines) -> None:
    m = machines(on_reset_request="reset")
    asyncio.run(m.run(for_=ms(1)))
    before = m.resets

    def request_reset() -> None:
        m.mem.u32[AIRCR] = SYSRESETREQ

    sampled = m.sample(request_reset, at=m.time + ms(5))

    async def body() -> tuple[bool, VirtualTime]:
        async with m.running(realtime=True):
            await sampled
            after_reset = paced(m)
            ended = await m.elapse(ms(5))
            return after_reset and paced(m), ended

    still_paced, ended = asyncio.run(body())
    assert still_paced
    assert m.resets == before + 1
    assert ended >= VirtualTime(ms(5).ps)


def test_a_paced_native_wait_takes_no_gil(machines: Machines) -> None:
    m = machines()
    never = m.ref.mem.u32[SRAM].eq(UNWRITTEN)
    before = m._handle.gil_entries()  # pyright: ignore[reportPrivateUsage]

    async def body() -> popcorn.Stop:
        async with m.running(realtime=True):
            return await m.wait_for(never, for_=ms(200))

    assert asyncio.run(body()).reason is StopReason.TIME
    assert m._handle.gil_entries() == before  # pyright: ignore[reportPrivateUsage]


def test_a_member_refuses_realtime_and_its_system_runs_on(u575: popcorn.PartDescription) -> None:
    a = member(u575, "link_ping", "a")
    b = member(u575, "link_echo", "b")
    system = System(
        {"a": a, "b": b}, [UartLink("a.USART1", "b.USART1", latency=us(20), baud=460_800)]
    )
    pointer = r"pace the system with system\.running\(realtime=True\)"

    async def body() -> None:
        with pytest.raises(ValueError, match=pointer):
            async with a.running(realtime=True):
                pass
        with pytest.raises(MachineBusy, match=pointer):
            a.start(realtime=True)
        with pytest.raises(MachineBusy, match=r"use the member's running\(\)"):
            a.start()
        async with system.running(realtime=True):
            await a.elapse(us(10))
            await in_flight(system)
            assert system_paced(system)
        async with a.running():
            await a.elapse(us(10))
            assert not paced(a)

    try:
        asyncio.run(body())
    finally:
        system.close()


def test_realtime_is_keyword_only(machines: Machines) -> None:
    m = machines()
    running: Any = m.running
    start: Any = m.start
    with pytest.raises(TypeError):
        running(True)
    with pytest.raises(TypeError):
        start(True)
    assert not session_open(m)


def quiet(pair: Build) -> System:
    """Two linked members asleep in `idle` with nothing due."""
    return pair(a_entry="idle", b_entry="idle")


async def flying(system: System) -> bool:
    """`system_paced` read from a task once the system's resume flies."""
    await in_flight(system)
    return system_paced(system)


def test_a_system_free_run_is_paced_only_when_asked(pair: Build) -> None:
    system = quiet(pair)
    b = system.members["b"]

    async def body() -> list[bool]:
        seen: list[bool] = []
        async with system.running():
            await b.elapse(us(100))
            seen.append(await flying(system))
        async with system.running(realtime=False):
            await b.elapse(us(100))
            seen.append(await flying(system))
        return seen

    assert not system_paced(system)
    assert asyncio.run(body()) == [False, False]


def test_a_paced_system_free_run_reads_paced_until_it_pauses(pair: Build) -> None:
    system = quiet(pair)
    b = system.members["b"]

    async def left_normally() -> bool:
        async with system.running(realtime=True):
            await b.elapse(us(100))
            return await flying(system)

    async def left_raising() -> bool:
        inside = False
        with pytest.raises(KeyError):
            async with system.running(realtime=True):
                await b.elapse(us(100))
                inside = await flying(system)
                raise KeyError("body")
        return inside

    async def halted() -> bool:
        system.start(realtime=True)
        await b.elapse(us(100))
        inside = await flying(system)
        system.halt()
        return inside

    async def timed_run() -> tuple[bool, bool]:
        run = asyncio.ensure_future(system.run(for_=ms(10)))
        inside = await flying(system)
        await run
        return inside, system_paced(system)

    async def unpaced_after() -> bool:
        async with system.running():
            await b.elapse(us(100))
            return await flying(system)

    assert asyncio.run(left_normally()) is True
    assert not system_paced(system)
    assert asyncio.run(left_raising()) is True
    assert not system_paced(system)
    assert asyncio.run(halted()) is True
    assert not system_paced(system)
    assert asyncio.run(timed_run()) == (False, False)
    assert asyncio.run(left_normally()) is True
    assert asyncio.run(unpaced_after()) is False


def test_a_refused_paced_start_leaves_the_next_run_unpaced(pair: Build) -> None:
    system = pair(a_entry="link_ping", b_entry="link_echo")
    a = system.members["a"]

    async def body() -> tuple[bool, bool]:
        goal = asyncio.create_task(a.run(until="idle", budget=10**12))
        await asyncio.sleep(0)
        with pytest.raises(MachineBusy):
            async with system.running(realtime=True):
                pass
        refused = system_paced(system)
        goal.cancel()
        with pytest.raises(asyncio.CancelledError):
            await goal
        run = asyncio.ensure_future(system.run(for_=ms(1)))
        inside = await flying(system)
        await run
        return refused, inside

    assert asyncio.run(body()) == (False, False)


def test_a_run_after_a_paced_free_run_s_error_and_a_restore_is_unpaced(
    u575: popcorn.PartDescription,
) -> None:
    a = member(u575, "idle", "a", models={"TIM6": Ticker})
    b = member(u575, "idle", "b")
    links = [UartLink("a.USART1", "b.USART1", latency=us(20), baud=460_800)]

    async def failing() -> None:
        with pytest.raises(popcorn.EmulationError) as raised:
            async with system.running(realtime=True):
                await b.elapse(ms(5))
        assert any("TIM6 tick" in note for note in raised.value.__notes__)

    async def timed_run() -> bool:
        run = asyncio.ensure_future(system.run(for_=ms(10)))
        inside = await flying(system)
        await run
        return inside

    with System({"a": a, "b": b}, links) as system:
        asyncio.run(system.run(for_=us(100)))
        taken = system.snapshot()
        ticker(a).raise_at = ticker(a).ticks + 5
        asyncio.run(failing())
        assert not system_paced(system)
        system.restore(taken)
        assert asyncio.run(timed_run()) is False
        assert not system_paced(system)


def test_a_member_elapse_in_a_paced_system_takes_its_duration_less_a_slice_and_a_quantum(
    pair: Build,
) -> None:
    system = quiet(pair)
    b = system.members["b"]

    async def body() -> float:
        async with system.running(realtime=True):
            started = time.monotonic()
            await b.elapse(ms(200))
            return time.monotonic() - started

    assert asyncio.run(body()) >= 0.175


def stamped_run(pair: Build, realtime: bool) -> tuple[bool, tuple[object, ...]]:
    """Whether the free run read paced after b's stop on a native Condition, then that stop, b's
    log and the tap of frames injected at 4, 20 and 35 ms of system time, over a free run to past
    50 ms."""
    system = pair()
    asyncio.run(to(system, at(3000)))
    past_done(system)
    b = system.members["b"]
    tap = system.tap("b.USART1")
    tap.frames()
    for data, micros in ((b"xyz", 4000), (b"pq", 20000), (b"k", 35000)):
        tap.inject(data, at=at(micros), towards="b.USART1")
    received = b.ref.var("log_len").ge(len(logged(b)) + 8)

    async def body() -> tuple[bool, popcorn.Stop]:
        async with system.running(realtime=realtime):
            stop = await b.wait_for(received)
            was_paced = await flying(system)
            await b.elapse(ms(50))
        return was_paced, stop

    was_paced, stop = asyncio.run(body())
    return was_paced, (stop.reason, stop.time, tuple(logged(b)), tuple(tap.frames()))


def test_paced_and_unpaced_system_free_runs_give_the_same_stamped_results(pair: Build) -> None:
    unpaced_read, unpaced = stamped_run(pair, realtime=False)
    assert not unpaced_read
    assert unpaced[0] is StopReason.USER
    frames = unpaced[3]
    assert isinstance(frames, tuple) and len(cast(tuple[object, ...], frames)) == 6
    assert stamped_run(pair, realtime=True) == (True, unpaced)


def test_system_realtime_is_keyword_only(pair: Build) -> None:
    system = quiet(pair)
    running: Any = system.running
    start: Any = system.start
    with pytest.raises(TypeError):
        running(True)
    with pytest.raises(TypeError):
        start(True)
    assert not system._free  # pyright: ignore[reportPrivateUsage]


def test_a_host_tool_talks_to_a_paced_system_member_through_its_pty(
    u575: popcorn.PartDescription,
) -> None:
    """A host tool's loop on a system: a pty on one member, a never-holding native wait per
    member and log reads of 10 ms that rebuild the member's goal, all in one paced free run."""
    board = popcorn.Machine(u575, image=popcorn.Image.elf(BOARD_ELF), name="board")
    board.reset()
    assert asyncio.run(board.run(until="ready", budget=1_000_000)).reason is StopReason.ADDRESS
    path = board.board.pty("USART1")
    peer = member(u575, "link_echo", "peer")
    system = System(
        {"board": board, "peer": peer},
        [UartLink("board.USART2", "peer.USART1", latency=us(20), baud=460_800)],
    )
    log = board.periph.USART3.port

    async def body() -> tuple[bytes, int, bool]:
        async with system.running(realtime=True):
            waits = [
                asyncio.ensure_future(m.wait_for(m.ref.mem.u32[SRAM].eq(UNWRITTEN), for_=ms(300)))
                for m in (board, peer)
            ]
            reads = 0

            async def show_logs() -> None:
                nonlocal reads
                while reads < 5:
                    await log.read(64, for_=ms(10))
                    reads += 1

            logs = asyncio.ensure_future(show_logs())
            reply = await asyncio.to_thread(client, path, b"ping\n")
            await logs
            still_paced = await flying(system)
            for stop in await asyncio.gather(*waits):
                assert stop.reason is StopReason.TIME
        return reply, reads, still_paced

    try:
        assert asyncio.run(body()) == (b"ping\n", 5, True)
    finally:
        system.close()
