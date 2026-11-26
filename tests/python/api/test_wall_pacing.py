"""`Machine.start(realtime=True)` and `Machine.running(realtime=True)`: a free run paced on wall
time, emulated time never ahead of the host's monotonic clock.

No case bounds wall time from above: load makes emulated time slower, never faster. The cases
compare virtual results, read the private `paced()` accessor, or bound emulated time by the wall
time that passed.
"""

from __future__ import annotations

import asyncio
import time
from typing import Any

import popcorn
import pytest
from popcorn import MachineBusy, StopReason, System, UartLink
from popcorn.units import VirtualTime, ms, us

from .conftest import BOARD_ELF, Machines
from .linked import member
from .test_pty import client

SLICE = ms(10)
AIRCR = 0xE000_ED0C
SYSRESETREQ = 0x05FA_0004
SRAM = 0x2000_8000
UNWRITTEN = 0x5A5A_A5A5


def paced(m: popcorn.Machine) -> bool:
    return m._handle.paced()  # pyright: ignore[reportPrivateUsage]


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
        async with system.running():
            await a.elapse(us(10))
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
