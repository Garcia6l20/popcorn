"""The virtual USB host of OTG_FS from Python: wiring, cable, enumeration state, control
requests, snapshots, the project, the CDC ACM stream, the HID streams and the USB Audio
2.0 function.

The firmware is the usb_cdc example's: TinyUSB 0.21.0, a CDC ACM plus HID composite device. The
audio tests run the usb_audio example's: a TinyUSB 0.21.0 UAC2 headset, 16 kHz mono 16-bit."""

from __future__ import annotations

import asyncio
import contextlib
import errno
import fcntl
import gc
import logging
import os
import re
import subprocess
import sys
import termios
import threading
import time
import tty
import warnings
import weakref
from collections.abc import Callable, Coroutine, Mapping
from pathlib import Path
from typing import Any, ClassVar, override

import popcorn
import pytest
from popcorn import StopReason, _core
from popcorn._refs import Pending
from popcorn._streams import Waited
from popcorn.board import (
    CdcLineCoding,
    CdcPacket,
    CdcStream,
    HidReport,
    HidStream,
    UacFrame,
    UsbData,
    UsbHost,
    UsbHostOptions,
    UsbState,
)
from popcorn.model import Model
from popcorn.units import VirtualDuration, VirtualTime, ms, s, us

from .conftest import BOARD_ELF, collected, late_drained_read, run_bounded, stalled
from .projects import Silent

HANG = 10.0

pytest_plugins = ["pytester"]

ROOT = Path(__file__).parents[3]
USB_ELF = ROOT / "examples" / "stm32u575" / "usb_cdc" / "prebuilt" / "usb_cdc.elf"
AUDIO_ELF = ROOT / "examples" / "stm32u575" / "usb_audio" / "prebuilt" / "usb_audio.elf"
OTG_ELF = ROOT / "examples" / "stm32u575" / "otg_fs" / "prebuilt" / "otg_fs_init.elf"
BUDGET = 5_000_000

GET_DESCRIPTOR = 6
SET_LINE_CODING = 0x20
GET_LINE_CODING = 0x21
LINE_CODING = bytes([0x00, 0xC2, 0x01, 0x00, 0x00, 0x00, 0x08])
SET_CONTROL_LINE_STATE = 0x22


def usb_machine(
    u575: popcorn.PartDescription,
    options: UsbHostOptions | None = None,
    elf: Path = USB_ELF,
    strict: bool = False,
    models: Mapping[str, type[Model]] | None = None,
) -> popcorn.Machine:
    m = popcorn.Machine(
        u575,
        image=popcorn.Image.elf(elf),
        usb={"OTG_FS": options or UsbHostOptions()},
        strict_peripherals=strict,
        models=models,
    )
    m.reset()
    return m


def configured(u575: popcorn.PartDescription) -> tuple[popcorn.Machine, UsbHost]:
    m = usb_machine(u575)
    host = m.periph.OTG_FS.host
    asyncio.run(host.wait_configured(for_=s(2)))
    return m, host


def test_python_states_match_the_native_device_states() -> None:
    assert {state.name: state.value for state in UsbState} == {
        state.name.rstrip("_").upper(): state.value for state in _core.UsbDeviceState
    }


def test_the_host_enumerates_from_power_on(u575: popcorn.PartDescription) -> None:
    m, host = configured(u575)
    assert host.attached
    assert (host.state, host.address, host.configuration) == (UsbState.CONFIGURED, 1, 1)
    assert host.failed_step is None
    assert host.device_descriptor[:2] == b"\x12\x01"
    assert host.strings[2] == "TinyUSB Device"
    assert [i.number for i in host.interfaces] == [0, 1, 2, 3]
    data = host.interfaces[1]
    assert [(e.number, e.is_in, e.max_packet) for e in data.endpoints] == [
        (2, False, 64),
        (2, True, 64),
    ]
    assert m.periph.SEC_OTG_FS.host is host


def test_control_requests_in_and_out(u575: popcorn.PartDescription) -> None:
    _, host = configured(u575)

    async def body() -> tuple[bytes, bytes, bytes]:
        head = await host.control(0x80, GET_DESCRIPTOR, 0x0100, 0, 8)
        sent = await host.control(0x21, SET_LINE_CODING, 0, 0, LINE_CODING)
        read = await host.control(0xA1, GET_LINE_CODING, 0, 0, 7)
        return head, sent, read

    head, sent, read = asyncio.run(body())
    assert head == host.device_descriptor[:8]
    assert sent == b""
    assert read == LINE_CODING


@pytest.mark.parametrize(
    ("args", "match"),
    [
        ((0x100, 6, 0, 0, 1), "request_type"),
        ((0x80, 6, 0x10000, 0, 1), "value"),
        ((0x80, 6, 0, 0, b"\x00"), "IN request"),
        ((0x00, 9, 1, 0, 2), "OUT request"),
        ((0x80, 6, 0, 0, 0x10000), "wLength"),
    ],
)
def test_control_refuses_malformed_requests(
    u575: popcorn.PartDescription, args: tuple[int, int, int, int, bytes | int], match: str
) -> None:
    host = usb_machine(u575).periph.OTG_FS.host
    with pytest.raises(ValueError, match=match):
        asyncio.run(host.control(*args))


def test_a_stall_raises_usb_stall(u575: popcorn.PartDescription) -> None:
    _, host = configured(u575)
    with pytest.raises(popcorn.UsbStall) as caught:
        asyncio.run(host.control(0x83, 0, 0, 0, 2))
    assert caught.value.status == "stalled"
    assert isinstance(caught.value, popcorn.UsbError)
    assert isinstance(caught.value, popcorn.EmulationError)


def test_a_device_that_never_answers_raises_usb_timeout(
    u575: popcorn.PartDescription,
) -> None:
    m = usb_machine(u575, UsbHostOptions(timeout=ms(20)))
    host = m.periph.OTG_FS.host
    asyncio.run(host.wait_configured(for_=s(2)))
    asyncio.run(m.run(for_=ms(20), stop_when=lambda _: host.hid(1).report_descriptor != b""))
    assert host.hid(1).report_descriptor != b""
    m.periph.OTG_FS.GAHBCFG.GINTMSK = 0
    before = m.time
    with pytest.raises(popcorn.UsbTimeout) as caught:
        asyncio.run(host.control(0x80, GET_DESCRIPTOR, 0x0100, 0, 18))
    assert caught.value.status == "timed_out"
    assert ms(20) <= m.time - before < ms(25)


def test_a_request_without_a_device_is_cancelled(u575: popcorn.PartDescription) -> None:
    host = usb_machine(u575, UsbHostOptions(attached=False)).periph.OTG_FS.host
    with pytest.raises(popcorn.UsbError) as caught:
        asyncio.run(host.control(0x80, GET_DESCRIPTOR, 0x0100, 0, 18))
    assert caught.value.status == "cancelled"
    assert not isinstance(caught.value, popcorn.UsbStall | popcorn.UsbTimeout)


def test_an_unplugged_cable_is_plugged_from_python(u575: popcorn.PartDescription) -> None:
    m = usb_machine(u575, UsbHostOptions(attached=False))
    host = m.periph.OTG_FS.host
    assert not host.attached
    with pytest.raises(popcorn.UsbTimeout, match="not configured, state DETACHED") as caught:
        asyncio.run(host.wait_configured(for_=ms(300)))
    assert caught.value.status == "DETACHED"
    assert host.state is UsbState.DETACHED
    asyncio.run(host.attach())
    asyncio.run(host.wait_configured(for_=ms(300)))
    assert host.state is UsbState.CONFIGURED
    m.reset()
    assert not host.attached


def test_a_snapshot_keeps_the_host_and_its_cable(u575: popcorn.PartDescription) -> None:
    m, host = configured(u575)
    saved = m.snapshot()
    asyncio.run(host.detach())
    assert host.state is UsbState.DETACHED
    m.restore(saved)
    assert host.attached
    assert host.state is UsbState.CONFIGURED
    assert asyncio.run(host.control(0x80, 8, 0, 0, 1)) == b"\x01"

    other = usb_machine(u575, UsbHostOptions(attached=False))
    other.restore(popcorn.Snapshot.from_bytes(saved.to_bytes()))
    assert other.periph.OTG_FS.host.attached
    assert other.periph.OTG_FS.host.state is UsbState.CONFIGURED


def test_a_controller_without_a_host_refuses_the_accessor(
    u575: popcorn.PartDescription,
) -> None:
    m = popcorn.Machine(u575, image=popcorn.Image.elf(OTG_ELF))
    with pytest.raises(popcorn.ModelError, match="no virtual USB host") as caught:
        _ = m.periph.OTG_FS.host
    assert caught.value.peripheral == "OTG_FS"
    with pytest.raises(popcorn.ModelError):
        _ = m.periph.USART1.host


@pytest.mark.parametrize(
    ("usb", "key"),
    [
        ({"USART1": UsbHostOptions()}, "usb.USART1"),
        ({"OTG_FS": UsbHostOptions(), "SEC_OTG_FS": UsbHostOptions()}, "usb.SEC_OTG_FS"),
        ({"OTG_FS": UsbHostOptions(reset=ms(0))}, "usb.OTG_FS"),
    ],
)
def test_usb_options_are_checked(
    u575: popcorn.PartDescription, usb: dict[str, UsbHostOptions], key: str
) -> None:
    with pytest.raises(popcorn.ConfigError) as caught:
        popcorn.Machine(u575, image=popcorn.Image.elf(USB_ELF), usb=usb)
    assert caught.value.key == key


def project(board: Mapping[str, popcorn.Periph]) -> popcorn.MachineDescription:
    return popcorn.MachineDescription(
        part="STM32U575QGIx",
        images=[popcorn.Elf(USB_ELF)],
        boot=popcorn.Boot(until="main", budget=BUDGET),
        board=board,
    )


def test_a_project_wires_the_host_and_its_timings(
    u575: popcorn.PartDescription, tmp_path: Path
) -> None:
    del u575
    host_options = UsbHostOptions(attached=False, debounce=ms(20))
    m = project({"OTG_FS": popcorn.Periph(host=host_options)}).machine()
    m.reset()
    host = m.periph.OTG_FS.host
    assert not host.attached
    asyncio.run(m.run(for_=ms(200)))
    assert host.state is UsbState.DETACHED
    asyncio.run(host.attach())
    start = m.time
    asyncio.run(host.wait_configured(for_=ms(200)))
    assert m.time - start < ms(100)


@pytest.mark.parametrize(
    "board",
    [
        {"USART1": popcorn.Periph(host=UsbHostOptions())},
        {"OTG_FS": popcorn.Periph(model=popcorn.Use(Silent), host=UsbHostOptions())},
    ],
)
def test_a_host_table_needs_a_usb_controller_with_the_built_in_model(
    u575: popcorn.PartDescription, board: dict[str, popcorn.Periph]
) -> None:
    del u575
    with pytest.raises(popcorn.ConfigError) as caught:
        project(board).machine()
    assert caught.value.key.endswith(".host")


@pytest.fixture(scope="session")
def u575_json(u575: popcorn.PartDescription) -> Path:
    """The cached STM32U575 description file, found before pytester moves HOME."""
    del u575
    from popcorn.stm32.description import cached_description

    return cached_description("STM32U575QGIx")


def test_a_boot_past_the_enumeration_is_cached_configured(
    u575_json: Path, pytester: pytest.Pytester
) -> None:
    pytester.makeconftest(
        "from pathlib import Path\n\nimport popcorn\nimport popcorn.pytest\n"
        "from popcorn.board import UsbHostOptions\n\n"
        'pytest_plugins = ["popcorn.pytest"]\n\n\n'
        "@popcorn.pytest.machine\n"
        "def usb():\n"
        "    return popcorn.MachineDescription(\n"
        '        part="STM32U575QGIx",\n'
        f"        description=Path({str(u575_json)!r}),\n"
        f"        images=[popcorn.Elf(Path({str(USB_ELF)!r}))],\n"
        f'        boot=popcorn.Boot(until="usb_configured", budget={BUDGET}),\n'
        '        board={"OTG_FS": popcorn.Periph(host=UsbHostOptions())},\n'
        "    )\n"
    )
    pytester.makepyfile(
        "from pathlib import Path\n\n\n"
        "async def test_state(usb):\n"
        "    host = usb.periph.OTG_FS.host\n"
        "    reply = await host.control(0x80, 8, 0, 0, 1)\n"
        "    with Path('states.txt').open('a') as states:\n"
        "        states.write(f'{host.state.name} {host.address} {reply.hex()}\\n')\n"
    )
    summaries: list[str] = []
    for _ in range(2):
        result = pytester.runpytest("-p", "no:asyncio")
        result.assert_outcomes(passed=1)
        summaries.append(next(line for line in result.outlines if "key(s)" in line))
    assert summaries == [
        "popcorn: 1 key(s), 1 boot(s), 0 from cache",
        "popcorn: 1 key(s), 0 boot(s), 1 from cache",
    ]
    states = (pytester.path / "states.txt").read_text().splitlines()
    assert states == ["CONFIGURED 1 01", "CONFIGURED 1 01"]


def line_states(host: UsbHost) -> list[int]:
    return [r.value for r in host.requests if r.request == SET_CONTROL_LINE_STATE]


def test_the_cdc_driver_sets_the_line_coding_then_dtr_and_rts(
    u575: popcorn.PartDescription,
) -> None:
    m, host = configured(u575)
    cdc = host.cdc()
    asyncio.run(m.run(for_=ms(10)))
    classes = [
        (r.request_type, r.request, r.value, r.index, r.length)
        for r in host.requests
        if r.request_type == 0x21 and r.index == 0
    ]
    assert classes == [(0x21, SET_LINE_CODING, 0, 0, 7), (0x21, SET_CONTROL_LINE_STATE, 3, 0, 0)]
    assert all(r.status == "completed" for r in host.requests)
    assert (cdc.bound, cdc.dtr, cdc.rts) == (True, True, True)
    assert cdc.line_coding == CdcLineCoding()
    assert cdc.serial_state == 0
    assert host.cdc() is cdc
    assert repr(cdc) == "CdcStream(OTG_FS, 0)"


def test_dtr_off_by_option_leaves_the_firmware_unconnected_until_python_sets_it(
    u575: popcorn.PartDescription,
) -> None:
    m = usb_machine(u575, UsbHostOptions(dtr=False))
    host = m.periph.OTG_FS.host
    cdc = host.cdc()

    async def body() -> tuple[bytes, bytes]:
        await host.wait_configured(for_=s(2))
        await cdc.write(b"abc")
        silent = await cdc.read(3, for_=ms(30))
        await cdc.set_control_line_state(dtr=True, rts=False)
        return silent, await cdc.read(3, for_=ms(30))

    silent, echoed = asyncio.run(body())
    assert silent == b""
    assert echoed == b"ABC"
    assert line_states(host) == [2, 1]
    assert (cdc.dtr, cdc.rts) == (True, False)
    assert m.var("cdc_connected").value == 1


def test_wait_ready_runs_past_configuration_until_the_control_line_state_ended(
    u575: popcorn.PartDescription,
) -> None:
    m = usb_machine(u575)
    host = m.periph.OTG_FS.host
    cdc = host.cdc()

    async def body() -> VirtualTime:
        await host.wait_configured(for_=s(2))
        configured_at = m.time
        assert (cdc.bound, cdc.ready, cdc.dtr) == (True, False, False)
        await cdc.wait_ready(for_=ms(20))
        return configured_at

    configured_at = asyncio.run(body())
    assert (cdc.ready, cdc.dtr, cdc.rts) == (True, True, True)
    [state] = [r for r in host.requests if r.request == SET_CONTROL_LINE_STATE]
    assert state.status == "completed"
    assert configured_at < state.at < m.time
    asyncio.run(cdc.wait_ready(for_=ms(1)))


def test_wait_ready_with_dtr_off_waits_for_the_control_line_state_too(
    u575: popcorn.PartDescription,
) -> None:
    m = usb_machine(u575, UsbHostOptions(dtr=False, rts=False))
    cdc = m.periph.OTG_FS.host.cdc()
    asyncio.run(cdc.wait_ready(for_=s(2)))
    assert (cdc.ready, cdc.dtr, cdc.rts) == (True, False, False)
    assert line_states(m.periph.OTG_FS.host) == [0]
    assert m.var("cdc_connected").value == 0


def test_wait_ready_raises_usb_timeout_unbound_or_not_ready(
    u575: popcorn.PartDescription,
) -> None:
    m = usb_machine(u575, UsbHostOptions(attached=False))
    host = m.periph.OTG_FS.host
    cdc = host.cdc()
    with pytest.raises(popcorn.UsbTimeout, match="not ready, unbound") as unbound:
        asyncio.run(cdc.wait_ready(for_=ms(5)))
    assert unbound.value.status == "unbound"

    async def configured_then_wait() -> None:
        await host.attach()
        await host.wait_configured(for_=s(1))
        await cdc.wait_ready(for_=us(200))

    with pytest.raises(popcorn.UsbTimeout, match="not ready, not_ready") as pending:
        asyncio.run(configured_then_wait())
    assert pending.value.status == "not_ready"
    assert cdc.bound


def test_ready_follows_the_binding_through_a_restore_and_an_unplug(
    u575: popcorn.PartDescription,
) -> None:
    m, host = configured(u575)
    cdc = host.cdc()
    early = m.snapshot()
    asyncio.run(cdc.wait_ready(for_=ms(20)))
    ready = m.snapshot()

    m.restore(early)
    assert (cdc.bound, cdc.ready) == (True, False)
    m.restore(ready)
    assert (cdc.bound, cdc.ready) == (True, True)
    asyncio.run(host.detach())
    assert (cdc.bound, cdc.ready) == (False, False)


def test_dtr_drops_only_on_request(u575: popcorn.PartDescription) -> None:
    m, host = configured(u575)
    cdc = host.cdc()

    async def body() -> bytes:
        await m.run(for_=ms(10))
        assert m.var("cdc_connected").value == 1
        await cdc.set_control_line_state(dtr=False)
        await m.run(for_=ms(10))
        await cdc.write(b"x")
        return await cdc.read(1, for_=ms(20))

    assert asyncio.run(body()) == b""
    assert m.var("cdc_connected").value == 0
    assert line_states(host) == [3, 2]


def test_set_line_coding_reaches_the_device(u575: popcorn.PartDescription) -> None:
    m, host = configured(u575)
    cdc = host.cdc()

    async def body() -> bytes:
        await cdc.set_line_coding(9600, data_bits=7, parity="E", stop_bits=2)
        return await host.control(0xA1, GET_LINE_CODING, 0, 0, 7)

    assert asyncio.run(body()) == bytes([0x80, 0x25, 0, 0, 2, 2, 7])
    assert cdc.line_coding == CdcLineCoding(9600, 7, "E", 2)
    del m


@pytest.mark.parametrize(
    ("kwargs", "match"),
    [
        ({"baud": 0}, "baud"),
        ({"data_bits": 9}, "data_bits"),
        ({"parity": "X"}, "parity"),
        ({"stop_bits": 3}, "stop_bits"),
    ],
)
def test_set_line_coding_refuses_bad_fields(
    u575: popcorn.PartDescription, kwargs: dict[str, Any], match: str
) -> None:
    cdc = usb_machine(u575).periph.OTG_FS.host.cdc()
    with pytest.raises(ValueError, match=match):
        asyncio.run(cdc.set_line_coding(**kwargs))


def test_a_request_with_no_driver_bound_raises(u575: popcorn.PartDescription) -> None:
    cdc = usb_machine(u575, UsbHostOptions(attached=False)).periph.OTG_FS.host.cdc()
    assert not cdc.bound
    with pytest.raises(popcorn.UsbError, match="no CDC ACM driver") as caught:
        asyncio.run(cdc.set_control_line_state(dtr=False))
    assert caught.value.status == "unbound"


def test_cdc_functions_are_checked_once_the_configuration_is_read(
    u575: popcorn.PartDescription,
) -> None:
    m = usb_machine(u575)
    host = m.periph.OTG_FS.host
    early = host.cdc(1)
    assert early.function == 1
    with pytest.raises(ValueError, match="0 or more"):
        host.cdc(-1)
    asyncio.run(host.wait_configured(for_=s(2)))
    with pytest.raises(ValueError, match="1 CDC ACM functions, no 2"):
        host.cdc(2)
    with pytest.raises(ValueError, match="no 1"):
        m.board.pty("OTG_FS", function=1)
    with pytest.raises(ValueError, match="UART has no function 1"):
        m.board.pty("USART1", function=1)


def test_a_pty_on_an_alias_is_keyed_by_the_controller(u575: popcorn.PartDescription) -> None:
    m = usb_machine(u575)
    path = m.board.pty("SEC_OTG_FS")
    assert m.board.ptys == {"OTG_FS": path}
    assert m.board.pty("OTG_FS") == path
    m.board.close()


def test_connect_pty_bridges_the_cdc_function_from_the_project(
    u575: popcorn.PartDescription,
) -> None:
    del u575
    periph = popcorn.Periph(host=UsbHostOptions(dtr=False, rts=False), connect="pty")
    m = project({"OTG_FS": periph}).machine()
    assert set(m.board.ptys) == {"OTG_FS"}
    m.reset()
    host = m.periph.OTG_FS.host
    asyncio.run(host.wait_configured(for_=s(2)))
    asyncio.run(m.run(for_=ms(10)))
    assert line_states(host) == [0]
    m.board.close()


def test_connect_pty_on_a_controller_without_a_host_is_refused(
    u575: popcorn.PartDescription,
) -> None:
    del u575
    with pytest.raises(popcorn.ModelError):
        project({"OTG_FS": popcorn.Periph(connect="pty")}).machine()


def test_bytes_written_unplugged_survive_a_restore_into_a_fresh_machine(
    u575: popcorn.PartDescription,
) -> None:
    m = usb_machine(u575, UsbHostOptions(attached=False))
    asyncio.run(m.periph.OTG_FS.host.cdc().write(b"queued"))
    saved = popcorn.Snapshot.from_bytes(m.snapshot().to_bytes())

    other = usb_machine(u575, UsbHostOptions(attached=False))
    host = other.periph.OTG_FS.host
    cdc = host.cdc()
    asyncio.run(cdc.write(b"stale"))
    other.restore(saved)
    assert not host.attached
    assert cdc.queued == 6

    async def body() -> bytes:
        await host.attach()
        await host.wait_configured(for_=s(1))
        return await cdc.read(6, for_=ms(50))

    assert asyncio.run(body()) == b"QUEUED"


async def queue_report(hid: HidStream, data: bytes) -> None:
    """Queue an output report without waiting for the device: the write is cancelled once its
    run started, which leaves the report queued."""
    writing = asyncio.create_task(hid.write_report(data))
    await asyncio.sleep(0)
    writing.cancel()
    with contextlib.suppress(asyncio.CancelledError):
        await writing


def test_hid_streams_exist_before_configuration_and_are_checked_after(
    u575: popcorn.PartDescription,
) -> None:
    m = usb_machine(u575)
    host = m.periph.OTG_FS.host
    early = host.hid(1)
    assert (early.function, early.bound, early.report_descriptor) == (1, False, b"")
    with pytest.raises(ValueError, match="0 or more"):
        host.hid(-1)
    asyncio.run(host.wait_configured(for_=s(2)))
    asyncio.run(m.run(for_=ms(20), stop_when=lambda _: early.report_descriptor != b""))
    assert early.report_descriptor != b""
    assert host.hid(1) is early
    assert early.bound
    assert repr(early) == "HidStream(OTG_FS, 1)"
    with pytest.raises(ValueError, match="2 HID functions, no 2"):
        host.hid(2)


def test_a_feature_request_with_no_hid_driver_bound_raises(
    u575: popcorn.PartDescription,
) -> None:
    hid = usb_machine(u575, UsbHostOptions(attached=False)).periph.OTG_FS.host.hid()
    with pytest.raises(popcorn.UsbError, match="no HID driver") as caught:
        asyncio.run(hid.get_feature(1, 2))
    assert caught.value.status == "unbound"
    with pytest.raises(popcorn.UsbError, match="no HID driver"):
        asyncio.run(hid.set_feature(b"\x01\x02"))


BAD_HID_CALLS: list[tuple[Callable[[HidStream], Coroutine[Any, Any, object]], str]] = [
    (lambda hid: hid.write_report(b""), "at least 2 bytes"),
    (lambda hid: hid.write_report(b"\x02"), "at least 2 bytes"),
    (lambda hid: hid.write_report(b"\x02" + bytes(0xFFFF)), "at most 0xffff"),
    (lambda hid: hid.write_report(b"\x00" + bytes(0x10000)), "at most 0xffff"),
    (lambda hid: hid.get_feature(256, 2), "report ID"),
    (lambda hid: hid.get_feature(1, 0), "length"),
    (lambda hid: hid.set_feature(b""), "at least"),
    (lambda hid: hid.read_reports(-1), "cannot read"),
]


@pytest.mark.parametrize(("call", "match"), BAD_HID_CALLS)
def test_hid_calls_refuse_bad_arguments(
    u575: popcorn.PartDescription,
    call: Callable[[HidStream], Coroutine[Any, Any, object]],
    match: str,
) -> None:
    hid = usb_machine(u575, UsbHostOptions(attached=False)).periph.OTG_FS.host.hid()
    with pytest.raises(ValueError, match=match):
        asyncio.run(call(hid))


def test_an_output_report_written_unplugged_survives_a_restore_into_a_fresh_machine(
    u575: popcorn.PartDescription,
) -> None:
    m = usb_machine(u575, UsbHostOptions(attached=False))
    asyncio.run(queue_report(m.periph.OTG_FS.host.hid(), b"\x02\x77"))
    assert m.periph.OTG_FS.host.hid().queued == 1
    saved = popcorn.Snapshot.from_bytes(m.snapshot().to_bytes())

    other = usb_machine(u575, UsbHostOptions(attached=False))
    host = other.periph.OTG_FS.host
    hid = host.hid()
    asyncio.run(queue_report(hid, b"\x02\x11"))
    asyncio.run(queue_report(hid, b"\x02\x12"))
    assert hid.queued == 2
    other.restore(saved)
    assert not host.attached
    assert hid.queued == 1

    async def body() -> None:
        await host.attach()
        await host.wait_configured(for_=s(1))
        await other.run(for_=ms(50), stop_when=lambda _: other.var("hid_led_writes").value >= 1)

    asyncio.run(body())
    assert (hid.queued, other.var("hid_led").value, other.var("hid_led_writes").value) == (
        0,
        0x77,
        1,
    )


def test_a_report_whose_await_is_cancelled_before_it_is_queued_is_not_done(
    u575: popcorn.PartDescription,
) -> None:
    m = usb_machine(u575, UsbHostOptions(attached=False))
    hid = m.periph.OTG_FS.host.hid()
    at = m.time + ms(1)
    writing = hid.write_report(b"\x02\x55", at=at)

    async def cancelled() -> None:
        task = asyncio.create_task(writing)
        await asyncio.sleep(0)
        task.cancel()
        with contextlib.suppress(asyncio.CancelledError):
            await task

    asyncio.run(cancelled())
    assert (writing.done(), hid.queued) == (False, 0)
    asyncio.run(m.run(for_=ms(2)))
    assert (writing.done(), hid.queued) == (True, 1)


def test_a_report_command_left_by_a_cancel_reports_its_later_failure(
    u575: popcorn.PartDescription, monkeypatch: pytest.MonkeyPatch
) -> None:
    m = usb_machine(u575, UsbHostOptions(attached=False))
    hid = m.periph.OTG_FS.host.hid()
    reported: list[tuple[str | None, type[object], str]] = []

    def report(raised: sys.UnraisableHookArgs) -> None:
        reported.append((raised.err_msg, type(raised.exc_value), str(raised.exc_value)))

    monkeypatch.setattr(sys, "unraisablehook", report)
    writing = hid.write_report(b"\x02\x55", at=m.time + ms(1))
    gone = weakref.ref(writing)

    async def cancelled(pending: Coroutine[Any, Any, VirtualTime]) -> None:
        task = asyncio.create_task(pending)
        await asyncio.sleep(0)
        task.cancel()
        with contextlib.suppress(asyncio.CancelledError):
            await task

    asyncio.run(cancelled(writing))
    del writing
    assert collected(gone)
    assert reported == []
    m.reset()
    assert len(reported) == 1
    assert reported[0][0] == "a command its awaiter cancelled failed later"
    assert "superseded by a reset" in reported[0][2]


def test_an_unplugged_function_keeps_its_report_descriptor_across_a_restore(
    u575: popcorn.PartDescription,
) -> None:
    m, host = configured(u575)
    hid = host.hid()
    asyncio.run(m.run(for_=ms(20), stop_when=lambda _: hid.report_descriptor != b""))
    descriptor = hid.report_descriptor
    assert descriptor != b""
    asyncio.run(host.detach())
    assert (hid.bound, hid.report_descriptor) == (False, descriptor)
    saved = popcorn.Snapshot.from_bytes(m.snapshot().to_bytes())
    m.restore(saved)
    assert (hid.bound, hid.report_descriptor) == (False, descriptor)

    fresh = usb_machine(u575)
    fresh.restore(saved)
    assert fresh.periph.OTG_FS.host.hid().report_descriptor == descriptor


def test_hid_wait_ready_runs_until_the_report_descriptor_is_read(
    u575: popcorn.PartDescription,
) -> None:
    _, host = configured(u575)
    first, second = host.hid(0), host.hid(1)
    assert (second.bound, second.ready, second.report_descriptor) == (True, False, b"")
    asyncio.run(second.wait_ready(for_=ms(50)))
    assert first.ready and second.ready
    assert second.report_descriptor != b""
    asyncio.run(host.detach())
    assert (second.bound, second.ready) == (False, False)
    with pytest.raises(popcorn.UsbTimeout, match="not ready, unbound"):
        asyncio.run(second.wait_ready(for_=ms(5)))


def test_a_count_ended_hid_read_takes_the_echoed_report_by_its_ready_time(
    u575: popcorn.PartDescription,
) -> None:
    _, host = configured(u575)
    hid = host.hid(1)

    async def scenario() -> list[HidReport]:
        await hid.wait_ready(for_=ms(50))
        await hid.write_report(b"\x00" + bytes(range(8)))
        return await hid.read_reports(1, for_=ms(50))

    [report] = asyncio.run(scenario())
    assert report.data == bytes(0xFF - n for n in range(8))


def audio_machine(
    u575: popcorn.PartDescription, options: UsbHostOptions | None = None
) -> popcorn.Machine:
    return usb_machine(u575, options, AUDIO_ELF)


def test_audio_functions_exist_before_configuration_and_are_checked_after(
    u575: popcorn.PartDescription,
) -> None:
    m = audio_machine(u575)
    host = m.periph.OTG_FS.host
    early = host.audio(1)
    assert (early.function, early.bound, early.ready, early.feature_units) == (1, False, False, ())
    assert (early.speaker.bound, early.speaker.format, early.speaker.rate) == (False, None, 0)
    with pytest.raises(ValueError, match="0 or more"):
        host.audio(-1)
    audio = host.audio()
    asyncio.run(audio.wait_ready(for_=s(2)))
    assert host.audio() is audio
    assert repr(audio) == "UacFunction(OTG_FS, 0)"
    assert (repr(audio.speaker), repr(audio.mic)) == ("UacSpeaker(OTG_FS, 0)", "UacMic(OTG_FS, 0)")
    with pytest.raises(ValueError, match="1 audio functions, no 2"):
        host.audio(2)


def test_audio_wait_ready_raises_unbound_when_unplugged(u575: popcorn.PartDescription) -> None:
    audio = audio_machine(u575, UsbHostOptions(attached=False)).periph.OTG_FS.host.audio()
    with pytest.raises(popcorn.UsbTimeout) as caught:
        asyncio.run(audio.wait_ready(for_=ms(5)))
    assert caught.value.status == "unbound"
    with pytest.raises(popcorn.UsbError) as refused:
        asyncio.run(audio.mic.start())
    assert refused.value.status == "unbound"
    with pytest.raises(popcorn.UsbError, match="no audio driver"):
        asyncio.run(audio.set_mute(2, 0, True))
    asyncio.run(audio.speaker.write([1, 2]))
    asyncio.run(audio.speaker.stop())
    assert audio.speaker.queued == 0


def test_a_drain_right_after_start_waits_for_the_first_packet_on_the_bus(
    u575: popcorn.PartDescription,
) -> None:
    m = audio_machine(u575)
    speaker = m.periph.OTG_FS.host.audio().speaker

    async def body() -> VirtualTime:
        await m.periph.OTG_FS.host.audio().wait_ready(for_=s(2))
        await speaker.start()
        written = m.time
        await speaker.write([1, 2, 3])
        await speaker.drain(for_=ms(10))
        return written

    written = asyncio.run(body())
    assert speaker.queued == 0
    assert not speaker.sending
    sent = speaker.sent_at
    assert sent is not None
    assert sent >= written


@pytest.mark.parametrize("drop", ["stop", "unplug"])
def test_a_drain_raises_stopped_when_the_last_packet_is_dropped_before_the_bus(
    u575: popcorn.PartDescription, drop: str
) -> None:
    m = popcorn.Machine(
        u575,
        image=popcorn.Image.elf(AUDIO_ELF),
        usb={"OTG_FS": UsbHostOptions()},
        slice_instructions=1000,
    )
    m.reset()
    host = m.periph.OTG_FS.host
    speaker = host.audio().speaker

    async def body() -> str:
        await host.audio().wait_ready(for_=s(2))
        await speaker.start()
        await speaker.write([1, 2, 3])
        await m.run(for_=ms(5), stop_when=lambda _: speaker.queued == 0 and speaker.sending)
        assert speaker.queued == 0 and speaker.sending
        at = m.time + VirtualDuration(1)
        stamped = speaker.stop(at=at) if drop == "stop" else host.detach(at=at)
        with pytest.raises(popcorn.UsbError) as caught:
            await speaker.drain()
        await stamped
        return caught.value.status

    assert asyncio.run(body()) == "stopped"
    assert not speaker.sending
    assert speaker.sent_at is None


def test_a_stop_during_drain_raises_stopped(u575: popcorn.PartDescription) -> None:
    m = audio_machine(u575)
    speaker = m.periph.OTG_FS.host.audio().speaker

    async def drained(_: VirtualTime) -> str:
        with pytest.raises(popcorn.UsbError) as caught:
            await speaker.drain()
        return caught.value.status

    async def queued(
        at: VirtualTime,
    ) -> tuple[Pending[VirtualTime], Pending[VirtualTime], asyncio.Task[tuple[VirtualTime, str]]]:
        written = speaker.write([1] * 1600)
        stopped = speaker.stop(at=at + ms(10))
        return written, stopped, asyncio.create_task(stalled(m, drained, at=at + ms(1)))

    async def body() -> str:
        await m.periph.OTG_FS.host.audio().wait_ready(for_=s(2))
        await speaker.start()
        async with m.running():
            _, (written, stopped, draining) = await stalled(m, queued)
            await written
            _, status = await draining
            await stopped
        return status

    assert asyncio.run(body()) == "stopped"
    assert speaker.queued == 0


def test_speaker_writes_refuse_bad_samples(u575: popcorn.PartDescription) -> None:
    m = audio_machine(u575)
    audio = m.periph.OTG_FS.host.audio()
    speaker = audio.speaker
    with pytest.raises(ValueError, match="4-byte sample"):
        asyncio.run(speaker.write([1 << 31]))
    asyncio.run(audio.wait_ready(for_=s(2)))
    with pytest.raises(ValueError, match="2-byte sample"):
        asyncio.run(speaker.write([0x8000]))
    with pytest.raises(ValueError, match="2-byte sample"):
        asyncio.run(speaker.write([True]))
    asyncio.run(speaker.write([-0x8000, 0x7FFF]))
    assert speaker.queued == 2
    with pytest.raises(ValueError, match="-32768 to 32767"):
        asyncio.run(audio.set_volume(2, 0, 0x8000))
    with pytest.raises(ValueError, match="cannot read -1 frames"):
        asyncio.run(audio.mic.read_frames(-1))


def test_drain_raises_while_the_speaker_does_not_run(u575: popcorn.PartDescription) -> None:
    m = audio_machine(u575)
    audio = m.periph.OTG_FS.host.audio()
    asyncio.run(audio.wait_ready(for_=s(2)))
    asyncio.run(audio.speaker.write([1, 2, 3]))
    with pytest.raises(popcorn.UsbError) as caught:
        asyncio.run(audio.speaker.drain())
    assert caught.value.status == "stopped"
    assert audio.speaker.queued == 3
    assert audio.speaker.sent_at is None


def test_a_start_inside_running_streams_from_the_background_run(
    u575: popcorn.PartDescription,
) -> None:
    m = audio_machine(u575)
    audio = m.periph.OTG_FS.host.audio()

    async def body() -> int:
        await audio.wait_ready(for_=s(2))
        async with m.running():
            await audio.mic.start()
            frames = await audio.mic.read_frames(5, for_=ms(20))
            await audio.mic.stop()
        return len(frames)

    assert asyncio.run(body()) == 5
    assert not audio.mic.running


def test_speaker_samples_written_unplugged_survive_a_restore_into_a_fresh_machine(
    u575: popcorn.PartDescription,
) -> None:
    m = audio_machine(u575, UsbHostOptions(attached=False))
    asyncio.run(m.periph.OTG_FS.host.audio().speaker.write([5, 6, 7]))
    saved = popcorn.Snapshot.from_bytes(m.snapshot().to_bytes())

    other = audio_machine(u575, UsbHostOptions(attached=False))
    host = other.periph.OTG_FS.host
    speaker = host.audio().speaker
    asyncio.run(speaker.write([1] * 10))
    other.restore(saved)
    assert speaker.queued == 3

    async def body() -> None:
        await host.attach()
        audio = host.audio()
        await audio.wait_ready(for_=s(1))
        await audio.speaker.start()
        await audio.speaker.drain(for_=ms(10))

    asyncio.run(body())
    assert speaker.queued == 0
    assert speaker.sent_at is not None


def test_a_restore_drops_mic_frames_and_keeps_the_streams_running(
    u575: popcorn.PartDescription,
) -> None:
    m = audio_machine(u575)
    audio = m.periph.OTG_FS.host.audio()

    async def start() -> None:
        await audio.wait_ready(for_=s(2))
        await audio.mic.start()
        await m.run(for_=ms(5))

    asyncio.run(start())
    saved = m.snapshot()
    asyncio.run(m.run(for_=ms(5)))
    assert audio.mic.available >= 5
    asyncio.run(audio.mic.stop())
    assert not audio.mic.running
    m.restore(saved)
    assert audio.mic.available == 0
    assert audio.mic.dropped == 0
    assert audio.mic.running
    frames = asyncio.run(audio.mic.read_frames(3, for_=ms(5)))
    assert len(frames) == 3


def gil_entries(m: popcorn.Machine) -> int:
    return m._handle.gil_entries()  # pyright: ignore[reportPrivateUsage]


def posted_without_the_gil(m: popcorn.Machine, post: Callable[[], Any]) -> None:
    """Post a command inside a free run and await it: it completes, and the machine's thread
    never took the GIL."""
    before = gil_entries(m)

    async def scenario() -> None:
        async with m.running():
            posted = post()
            if posted is not None:
                await posted

    asyncio.run(scenario())
    assert gil_entries(m) == before


def usb_link_of(owner: object) -> Any:
    linked: Any = owner
    return linked._link


type Command = Callable[[popcorn.Machine, UsbHost, Any, Any], Any]

CDC_COMMANDS: dict[str, Command] = {
    "cdc-write": lambda m, host, cdc, hid: cdc.write(b"hi"),
    "cdc-send": lambda m, host, cdc, hid: m._post(  # pyright: ignore[reportPrivateUsage]
        usb_link_of(cdc).command_send(b"hi")
    ),
    "cdc-line-coding": lambda m, host, cdc, hid: m._post(  # pyright: ignore[reportPrivateUsage]
        usb_link_of(cdc).command_set_line_coding(9600, 0, 0, 8)
    ),
    "cdc-control-lines": lambda m, host, cdc, hid: m._post(  # pyright: ignore[reportPrivateUsage]
        usb_link_of(cdc).command_set_control_line_state(True, True)
    ),
    "hid-write": lambda m, host, cdc, hid: m._post(  # pyright: ignore[reportPrivateUsage]
        usb_link_of(hid).command_write(b"\x00\x01")
    ),
    "hid-get-report": lambda m, host, cdc, hid: m._post(  # pyright: ignore[reportPrivateUsage]
        usb_link_of(hid).command_get_report(3, 0, 8)
    ),
    "hid-set-report": lambda m, host, cdc, hid: m._post(  # pyright: ignore[reportPrivateUsage]
        usb_link_of(hid).command_set_report(3, 0, b"\x01")
    ),
    "control": lambda m, host, cdc, hid: m._post(  # pyright: ignore[reportPrivateUsage]
        usb_link_of(host).command_control(usb_link_of(host).ticket(), 0x80, 6, 0x0100, 0, 18, b"")
    ),
    "detach": lambda m, host, cdc, hid: host.detach(),
    "attach": lambda m, host, cdc, hid: host.attach(),
    "suspend": lambda m, host, cdc, hid: host.suspend(),
    "resume": lambda m, host, cdc, hid: host.resume(),
    "time": lambda m, host, cdc, hid: m._post(None),  # pyright: ignore[reportPrivateUsage]
}


@pytest.mark.parametrize("kind", list(CDC_COMMANDS))
def test_a_usb_command_runs_on_the_machine_thread_without_the_gil(
    u575: popcorn.PartDescription, kind: str
) -> None:
    m, host = configured(u575)
    cdc, hid = host.cdc(), host.hid(0)
    asyncio.run(host.hid(1).wait_ready(for_=ms(50)))
    posted_without_the_gil(m, lambda: CDC_COMMANDS[kind](m, host, cdc, hid))


UAC_COMMANDS: dict[str, Callable[[popcorn.Machine, Any], Any]] = {
    "uac-start": lambda m, audio: m._post(  # pyright: ignore[reportPrivateUsage]
        usb_link_of(audio).command_start(False)
    ),
    "uac-stop": lambda m, audio: audio.speaker.stop(),
    "uac-write": lambda m, audio: audio.speaker.write([0, 0]),
    "uac-set-feature": lambda m, audio: m._post(  # pyright: ignore[reportPrivateUsage]
        usb_link_of(audio).command_set_feature(2, 0, 1, 1)
    ),
}


@pytest.mark.parametrize("kind", list(UAC_COMMANDS))
def test_an_audio_command_runs_on_the_machine_thread_without_the_gil(
    u575: popcorn.PartDescription, kind: str
) -> None:
    m = audio_machine(u575)
    audio = m.periph.OTG_FS.host.audio()
    asyncio.run(audio.wait_ready(for_=s(2)))
    posted_without_the_gil(m, lambda: UAC_COMMANDS[kind](m, audio))


type UsbCall = Callable[[UsbHost, Any, Any], Coroutine[Any, Any, object]]


async def cdc_read(host: UsbHost, cdc: Any, hid: Any) -> object:
    await cdc.write(b"abc")
    return await cdc.read(3, for_=ms(50))


async def cdc_read_packets(host: UsbHost, cdc: Any, hid: Any) -> object:
    await cdc.write(b"abc")
    return await cdc.read_packets(1, for_=ms(50))


USB_CALLS: dict[str, UsbCall] = {
    "cdc-read": cdc_read,
    "cdc-read-packets": cdc_read_packets,
    "cdc-ready": lambda host, cdc, hid: cdc.wait_ready(for_=ms(50)),
    "cdc-line-coding": lambda host, cdc, hid: cdc.set_line_coding(9600),
    "cdc-control-lines": lambda host, cdc, hid: cdc.set_control_line_state(dtr=True),
    "hid-ready": lambda host, cdc, hid: hid.wait_ready(for_=ms(50)),
    "hid-write-report": lambda host, cdc, hid: hid.write_report(b"\x02\x11"),
    "hid-get-feature": lambda host, cdc, hid: hid.get_feature(1, 2),
    "hid-set-feature": lambda host, cdc, hid: hid.set_feature(b"\x01\x02"),
    "hid-read-reports": lambda host, cdc, hid: hid.read_reports(1, for_=ms(20)),
    "control": lambda host, cdc, hid: host.control(0x80, 6, 0x0100, 0, 18),
    "configured": lambda host, cdc, hid: host.wait_configured(for_=ms(10)),
    "attach": lambda host, cdc, hid: host.attach(),
}


@pytest.mark.parametrize("running", [False, True], ids=["parked", "running"])
@pytest.mark.parametrize("kind", list(USB_CALLS))
def test_a_usb_call_waits_on_the_machine_thread_without_the_gil(
    u575: popcorn.PartDescription, kind: str, running: bool
) -> None:
    m, host = configured(u575)
    cdc, hid = host.cdc(), host.hid(0 if kind != "hid-ready" else 1)

    async def scenario() -> None:
        if running:
            async with m.running():
                await USB_CALLS[kind](host, cdc, hid)
        else:
            await USB_CALLS[kind](host, cdc, hid)

    asyncio.run(scenario())
    assert gil_entries(m) == 0


async def speaker_drained(audio: Any) -> object:
    await audio.speaker.start()
    await audio.speaker.write([1, 2, 3, 4])
    return await audio.speaker.drain(for_=ms(10))


async def mic_read(audio: Any) -> object:
    await audio.mic.start()
    return await audio.mic.read_frames(2, for_=ms(20))


UAC_CALLS: dict[str, Callable[[Any], Coroutine[Any, Any, object]]] = {
    "ready": lambda audio: audio.wait_ready(for_=ms(10)),
    "speaker-start-write-drain": speaker_drained,
    "mic-start-read": mic_read,
    "set-volume": lambda audio: audio.set_volume(2, 0, 0x100),
}


@pytest.mark.parametrize("running", [False, True], ids=["parked", "running"])
@pytest.mark.parametrize("kind", list(UAC_CALLS))
def test_an_audio_call_waits_on_the_machine_thread_without_the_gil(
    u575: popcorn.PartDescription, kind: str, running: bool
) -> None:
    m = audio_machine(u575)
    audio = m.periph.OTG_FS.host.audio()
    asyncio.run(audio.wait_ready(for_=s(2)))

    async def scenario() -> None:
        if running:
            async with m.running():
                await UAC_CALLS[kind](audio)
        else:
            await UAC_CALLS[kind](audio)

    asyncio.run(scenario())
    assert gil_entries(m) == 0


@pytest.mark.parametrize("running", [False, True], ids=["parked", "running"])
def test_a_failed_enumeration_raises_with_its_step_without_the_gil(
    u575: popcorn.PartDescription, running: bool
) -> None:
    m = usb_machine(u575, UsbHostOptions(timeout=ms(1)), OTG_ELF)
    host = m.periph.OTG_FS.host

    async def scenario() -> None:
        if running:
            async with m.running():
                await host.wait_configured(for_=ms(300))
        else:
            await host.wait_configured(for_=ms(300))

    with pytest.raises(popcorn.UsbTimeout, match="enumeration failed at get_device_head") as caught:
        asyncio.run(scenario())
    assert caught.value.status == "get_device_head"
    assert gil_entries(m) == 0


@pytest.mark.parametrize("running", [False, True], ids=["parked", "running"])
def test_concurrent_control_requests_each_take_their_own_result(
    u575: popcorn.PartDescription, running: bool
) -> None:
    """Running, the first request takes its result only once the second one's result waits
    too, and the second one starts waiting only after that take."""
    m, host = configured(u575)

    wait, post = host._wait, host._post  # pyright: ignore[reportPrivateUsage]
    first_taken = asyncio.Event()
    second_posted = asyncio.Event()
    second: list[Any] = []
    waits = 0
    first_waited = False
    takes = 0

    async def wait_second_after_first_took(ready: Any, for_: Any, deadline: Any) -> Waited:
        nonlocal waits, first_waited
        waits += 1
        if waits == 1:
            await wait(ready, for_, deadline)
            await second_posted.wait()
            done = await wait(second[0], None, None)
            first_waited = True
            return done
        second.append(ready)
        second_posted.set()
        await first_taken.wait()
        return await wait(ready, for_, deadline)

    def mark_first_take(command: Any, *args: Any, **kwargs: Any) -> Any:
        nonlocal takes
        posted = post(command, *args, **kwargs)
        if first_waited and takes == 0:
            takes += 1

            async def taken() -> Any:
                done = await posted
                first_taken.set()
                return done

            return taken()
        return posted

    if running:
        host._wait = wait_second_after_first_took  # pyright: ignore[reportPrivateUsage]
        host._post = mark_first_take  # pyright: ignore[reportPrivateUsage]

    async def both() -> tuple[UsbData, UsbData]:
        return await asyncio.gather(
            host.control(0x80, GET_DESCRIPTOR, 0x0100, 0, 18),
            host.control(0x80, GET_DESCRIPTOR, 0x0100, 0, 8),
        )

    async def one_then_the_other() -> tuple[UsbData, UsbData]:
        longer = await host.control(0x80, GET_DESCRIPTOR, 0x0100, 0, 18)
        return longer, await host.control(0x80, GET_DESCRIPTOR, 0x0100, 0, 8)

    async def scenario() -> tuple[UsbData, UsbData]:
        if running:
            async with m.running():
                return await both()
        return await one_then_the_other()

    longer, shorter = run_bounded(scenario(), HANG)
    assert (len(longer), len(shorter)) == (18, 8)
    assert longer[:8] == shorter


@pytest.mark.parametrize("when", ["post", "in_flight", "ended", "twice"])
def test_a_cancelled_control_request_gives_its_result_up(
    u575: popcorn.PartDescription, when: str
) -> None:
    """Cancelled after its command ran but before the post returned, while the transfer runs,
    once it ended, and twice while it runs: no result stays behind."""
    m, host = configured(u575)
    post = host._post  # pyright: ignore[reportPrivateUsage]
    wait = host._wait  # pyright: ignore[reportPrivateUsage]
    reached = asyncio.Event()

    async def hang() -> None:
        reached.set()
        await asyncio.Event().wait()

    def post_then_hang(command: Any, *args: Any, **kwargs: Any) -> Any:
        posted = post(command, *args, **kwargs)

        async def held() -> Any:
            await posted
            await hang()

        return held()

    async def hang_instead(ready: Any, for_: Any, deadline: Any) -> Waited:
        await hang()
        raise AssertionError

    async def wait_then_hang(ready: Any, for_: Any, deadline: Any) -> Waited:
        await wait(ready, for_, deadline)
        await hang()
        raise AssertionError

    if when == "post":
        host._post = post_then_hang  # pyright: ignore[reportPrivateUsage]
    elif when == "ended":
        host._wait = wait_then_hang  # pyright: ignore[reportPrivateUsage]
    else:
        host._wait = hang_instead  # pyright: ignore[reportPrivateUsage]

    async def scenario() -> None:
        task = asyncio.create_task(host.control(0x80, GET_DESCRIPTOR, 0x0100, 0, 8))
        await reached.wait()
        task.cancel()
        if when == "twice":
            task.cancel()
        with pytest.raises(asyncio.CancelledError):
            await task
        host._post = post  # pyright: ignore[reportPrivateUsage]
        host._wait = wait  # pyright: ignore[reportPrivateUsage]
        await m.run(for_=ms(20))

    run_bounded(scenario(), HANG)
    assert host._link.take_results() == []  # pyright: ignore[reportPrivateUsage]


def test_a_stale_control_forget_after_a_restore_leaves_the_new_request(
    u575: popcorn.PartDescription,
) -> None:
    """The restore rewinds the transfer ids, so the new request reuses the cancelled one's id."""
    m, host = configured(u575)
    wait = host._wait  # pyright: ignore[reportPrivateUsage]
    saved = m.snapshot()
    reached = asyncio.Event()

    async def hang_instead(ready: Any, for_: Any, deadline: Any) -> Waited:
        reached.set()
        await asyncio.Event().wait()
        raise AssertionError

    async def scenario() -> UsbData:
        host._wait = hang_instead  # pyright: ignore[reportPrivateUsage]
        async with m.running():
            first = asyncio.create_task(host.control(0x80, GET_DESCRIPTOR, 0x0100, 0, 8))
            await reached.wait()
        m.restore(saved)

        async def cancel_first_then_wait(ready: Any, for_: Any, deadline: Any) -> Waited:
            first.cancel()
            with contextlib.suppress(asyncio.CancelledError):
                await first
            return await wait(ready, for_, deadline)

        host._wait = cancel_first_then_wait  # pyright: ignore[reportPrivateUsage]
        return await host.control(0x80, GET_DESCRIPTOR, 0x0100, 0, 18)

    assert len(run_bounded(scenario(), HANG)) == 18


def test_a_control_wait_ended_before_its_result_gives_the_result_up(
    u575: popcorn.PartDescription,
) -> None:
    m, host = configured(u575)
    now = m.time

    async def idle(ready: Any, for_: Any, deadline: Any) -> Waited:
        return Waited(now, None)

    host._wait = idle  # pyright: ignore[reportPrivateUsage]

    async def scenario() -> None:
        with pytest.raises(popcorn.EmulationError, match="the run ended before control"):
            await host.control(0x80, GET_DESCRIPTOR, 0x0100, 0, 8)
        await m.run(for_=ms(20))

    run_bounded(scenario(), HANG)
    assert host._link.take_results() == []  # pyright: ignore[reportPrivateUsage]


class LinkSpy:
    def __init__(self, link: Any) -> None:
        self.link = link
        self.forgotten: list[int] = []
        self.taken: list[int] = []

    def forget(self, operation: int) -> None:
        self.forgotten.append(operation)
        self.link.forget(operation)

    def take_result(self, operation: int) -> Any:
        self.taken.append(operation)
        return self.link.take_result(operation)

    def __getattr__(self, name: str) -> Any:
        return getattr(self.link, name)


type RequestRig = tuple[popcorn.Machine, Any, Callable[[], Coroutine[Any, Any, VirtualTime]], str]


def cdc_request(u575: popcorn.PartDescription) -> RequestRig:
    m, host = configured(u575)
    cdc = host.cdc()
    return (
        m,
        cdc,
        lambda: cdc.set_line_coding(9600),
        "the run ended before SET_LINE_CODING 9600 8N1 did",
    )


def hid_request(u575: popcorn.PartDescription) -> RequestRig:
    m, host = configured(u575)
    hid = host.hid(0)
    return (
        m,
        hid,
        lambda: hid.set_feature(b"\x01\x02"),
        "the run ended before SET_REPORT feature 1 did",
    )


def uac_start_request(u575: popcorn.PartDescription) -> RequestRig:
    m = audio_machine(u575)
    audio = m.periph.OTG_FS.host.audio()
    asyncio.run(audio.wait_ready(for_=ms(200)))
    return m, audio.mic, lambda: audio.mic.start(), "the run ended before the start did"


def uac_set_request(u575: popcorn.PartDescription) -> RequestRig:
    m = audio_machine(u575)
    audio = m.periph.OTG_FS.host.audio()
    asyncio.run(audio.wait_ready(for_=ms(200)))
    return m, audio, lambda: audio.set_mute(2, 0, True), "the run ended before it did"


REQUEST_RIGS = {
    "cdc": cdc_request,
    "hid": hid_request,
    "uac-start": uac_start_request,
    "uac-set": uac_set_request,
}


@pytest.mark.parametrize("kind", list(REQUEST_RIGS))
def test_a_request_wait_ended_before_its_result_gives_the_request_up(
    u575: popcorn.PartDescription, kind: str
) -> None:
    m, owner, call, text = REQUEST_RIGS[kind](u575)
    spy = LinkSpy(owner._link)  # pyright: ignore[reportPrivateUsage]
    owner._link = spy  # pyright: ignore[reportPrivateUsage]
    now = m.time

    async def idle(ready: Any, for_: Any, deadline: Any) -> Waited:
        return Waited(now, None)

    owner._wait = idle  # pyright: ignore[reportPrivateUsage]

    async def scenario() -> None:
        with pytest.raises(popcorn.EmulationError, match=re.escape(text)):
            await call()
        await m.run(for_=ms(20))

    run_bounded(scenario(), HANG)
    assert len(spy.forgotten) == 1
    assert owner._pending == set()  # pyright: ignore[reportPrivateUsage]


@pytest.mark.parametrize("kind", list(REQUEST_RIGS))
def test_a_request_returns_the_time_its_wait_stopped_at(
    u575: popcorn.PartDescription, kind: str
) -> None:
    m, owner, call, _ = REQUEST_RIGS[kind](u575)
    wait = owner._wait  # pyright: ignore[reportPrivateUsage]
    stops: list[VirtualTime] = []

    async def recording(ready: Any, for_: Any, deadline: Any) -> Waited:
        waited: Waited = await wait(ready, for_, deadline)
        stops.append(waited.time)
        return waited

    owner._wait = recording  # pyright: ignore[reportPrivateUsage]
    posted = m.time
    done = run_bounded(call(), HANG)
    assert stops
    assert done == stops[-1] and done > posted
    assert owner._pending == set()  # pyright: ignore[reportPrivateUsage]


@pytest.mark.parametrize("kind", list(REQUEST_RIGS))
def test_a_request_discarded_while_it_waits_takes_no_result_and_is_forgotten(
    u575: popcorn.PartDescription, kind: str
) -> None:
    _, owner, call, text = REQUEST_RIGS[kind](u575)
    spy = LinkSpy(owner._link)  # pyright: ignore[reportPrivateUsage]
    owner._link = spy  # pyright: ignore[reportPrivateUsage]
    wait = owner._wait  # pyright: ignore[reportPrivateUsage]

    async def discarding(ready: Any, for_: Any, deadline: Any) -> Waited:
        owner.discard()
        return await wait(ready, for_, deadline)

    owner._wait = discarding  # pyright: ignore[reportPrivateUsage]

    async def scenario() -> None:
        with pytest.raises(popcorn.EmulationError, match=re.escape(text)):
            await call()

    run_bounded(scenario(), HANG)
    assert len(spy.forgotten) == 1


class FailOnce(logging.Filter):
    """Raises on the first record it sees, passes the others."""

    def __init__(self) -> None:
        super().__init__()
        self.failed = False

    @override
    def filter(self, record: logging.LogRecord) -> bool:
        if not self.failed:
            self.failed = True
            raise RuntimeError("filter failed")
        return True


def test_a_cdc_pty_overflow_warning_reaches_a_raising_filter_off_the_machine_thread(
    u575: popcorn.PartDescription,
) -> None:
    """The firmware echoes what the pty sends and nothing reads the echo, so the bridge's output
    passes its 64 KiB bound and warns once. Each read of the running machine flushes its log
    records on the test thread: the raising filter runs there, and its error comes out of the
    next read while the free run goes on."""
    m, _ = configured(u575)
    path = m.board.pty("OTG_FS")
    fd = os.open(path, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
    tty.setraw(fd)
    failing = FailOnce()
    logger = logging.getLogger("popcorn")
    logger.addFilter(failing)
    chunk = bytes(4096)
    raised: list[RuntimeError] = []

    async def scenario() -> bool:
        deadline = time.monotonic() + HANG - 1
        async with m.running():
            while not raised and time.monotonic() < deadline:
                with contextlib.suppress(BlockingIOError):
                    os.write(fd, chunk)
                try:
                    await m.read(m.ref.reg.r0)
                except RuntimeError as error:
                    raised.append(error)
            return m.busy

    try:
        assert run_bounded(scenario(), HANG)
    finally:
        logger.removeFilter(failing)
        os.close(fd)
    assert failing.failed
    assert [str(error) for error in raised] == ["filter failed"]


def test_a_cdc_pty_loses_its_exclusive_flag_when_the_device_detaches_and_attaches(
    u575: popcorn.PartDescription,
) -> None:
    m, host = configured(u575)
    path = m.board.pty("OTG_FS")

    def hold_exclusively() -> int:
        fd = os.open(path, os.O_RDWR | os.O_NOCTTY)
        fcntl.ioctl(fd, termios.TIOCEXCL)
        asyncio.run(m.run(for_=ms(1)))
        with pytest.raises(OSError) as busy:
            os.close(os.open(path, os.O_RDWR | os.O_NOCTTY))
        assert busy.value.errno == errno.EBUSY
        return fd

    def reopens(held: int) -> None:
        asyncio.run(m.run(for_=ms(1)))
        os.close(os.open(path, os.O_RDWR | os.O_NOCTTY))
        os.close(held)

    held = hold_exclusively()
    asyncio.run(host.detach())
    asyncio.run(m.run(for_=ms(1)))
    with pytest.raises(OSError) as detached:
        os.open(path, os.O_RDWR | os.O_NOCTTY)
    assert detached.value.errno == errno.EIO
    asyncio.run(host.attach())
    asyncio.run(host.wait_configured(for_=s(2)))
    reopens(held)
    held = hold_exclusively()
    asyncio.run(host.detach())
    asyncio.run(host.attach())
    asyncio.run(host.wait_configured(for_=s(2)))
    reopens(held)


def test_a_cdc_pty_opens_again_once_the_last_client_closed_it(
    u575: popcorn.PartDescription,
) -> None:
    m, _ = configured(u575)
    path = m.board.pty("OTG_FS")

    def open_client() -> int:
        return os.open(path, os.O_RDWR | os.O_NOCTTY)

    first = open_client()
    fcntl.ioctl(first, termios.TIOCEXCL)
    asyncio.run(m.run(for_=ms(1)))
    with pytest.raises(OSError) as busy:
        open_client()
    assert busy.value.errno == errno.EBUSY
    os.close(first)
    asyncio.run(m.run(for_=ms(1)))
    os.close(open_client())


EXCLUSIVE_ROUNDS = """
import errno, fcntl, os, sys, termios, time
path, rounds, stuck = sys.argv[1], int(sys.argv[2]), 0


def opens() -> bool:
    deadline = time.monotonic() + 1
    while True:
        try:
            os.close(os.open(path, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK))
            return True
        except OSError as refused:
            if refused.errno != errno.EBUSY or time.monotonic() > deadline:
                return False
            time.sleep(0.001)


for _ in range(rounds):
    holder = os.fork()
    if holder == 0:
        try:
            fd = os.open(path, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
        except OSError:
            os._exit(2)
        fcntl.ioctl(fd, termios.TIOCEXCL)
        os._exit(0)
    held = os.waitstatus_to_exitcode(os.waitpid(holder, 0)[1])
    if held != 0:
        assert opens(), "held"
        continue
    stuck += not opens()
print(stuck)
"""


@pytest.mark.parametrize("running", [False, True], ids=["parked", "running"])
def test_a_tool_exiting_with_the_cdc_pty_exclusive_lets_the_next_open_succeed_within_1_s(
    u575: popcorn.PartDescription, running: bool
) -> None:
    """Each round a process opens the pty, sets TIOCEXCL and exits, then the test polls the pty
    until an open succeeds, up to 1 s. The bridge's watcher clears the flag after the close,
    with the machine parked or running, and no round hits the deadline."""
    m, _ = configured(u575)
    path = m.board.pty("OTG_FS")

    def rounds() -> int:
        done = subprocess.run(
            [sys.executable, "-c", EXCLUSIVE_ROUNDS, path, "200"],
            capture_output=True,
            text=True,
            check=True,
            timeout=HANG,
        )
        return int(done.stdout)

    async def scenario() -> int:
        async with m.running():
            return await asyncio.to_thread(rounds)

    assert (run_bounded(scenario(), HANG) if running else rounds()) == 0
    m.board.close()


def pty_machine(
    options: UsbHostOptions, u575: popcorn.PartDescription
) -> tuple[popcorn.Machine, UsbHost, str]:
    m = usb_machine(u575, options)
    host = m.periph.OTG_FS.host
    asyncio.run(host.wait_configured(for_=s(2)))
    path = m.board.pty("OTG_FS")
    asyncio.run(m.run(for_=ms(5)))
    return m, host, path


def settle(m: popcorn.Machine) -> None:
    asyncio.run(m.run(for_=ms(5)))


def run_until_dtr(m: popcorn.Machine, cdc: CdcStream, dtr: bool) -> None:
    for _ in range(40):
        if cdc.dtr == dtr:
            return
        settle(m)


def test_a_cdc_pty_open_raises_dtr_and_the_last_close_drops_it(
    u575: popcorn.PartDescription,
) -> None:
    m, host, path = pty_machine(UsbHostOptions(dtr=False, rts=False), u575)
    cdc = host.cdc()
    assert (cdc.dtr, cdc.rts, line_states(host)) == (False, False, [0])

    fd = os.open(path, os.O_RDWR | os.O_NOCTTY)
    settle(m)
    assert (cdc.dtr, cdc.rts, line_states(host)) == (True, True, [0, 3])

    os.close(fd)
    settle(m)
    assert (cdc.dtr, cdc.rts, line_states(host)) == (False, False, [0, 3, 0])

    fd = os.open(path, os.O_RDWR | os.O_NOCTTY)
    settle(m)
    assert (cdc.dtr, line_states(host)) == (True, [0, 3, 0, 3])
    os.close(fd)
    m.board.close()


def test_a_tool_closing_the_cdc_pty_alone_drops_dtr_in_a_free_run(
    u575: popcorn.PartDescription,
) -> None:
    """Inside `running()` the tool's close is the only host action, and the firmware sees DTR
    drop."""
    m, host, path = pty_machine(UsbHostOptions(dtr=False, rts=False), u575)
    cdc = host.cdc()
    fd = os.open(path, os.O_RDWR | os.O_NOCTTY)
    settle(m)
    assert cdc.dtr

    async def scenario() -> None:
        async with m.running():
            os.close(fd)
            while cdc.dtr:
                await asyncio.sleep(0.001)

    run_bounded(scenario(), HANG)
    assert line_states(host) == [0, 3, 0]
    m.board.close()


def test_a_cdc_pty_open_sends_nothing_while_dtr_is_already_set(
    u575: popcorn.PartDescription,
) -> None:
    m, host, path = pty_machine(UsbHostOptions(), u575)
    assert line_states(host) == [3]
    fd = os.open(path, os.O_RDWR | os.O_NOCTTY)
    settle(m)
    assert line_states(host) == [3]
    os.close(fd)
    settle(m)
    assert (host.cdc().dtr, line_states(host)) == (False, [3, 0])
    m.board.close()


def test_a_cdc_pty_open_and_close_loop_toggles_dtr_every_round(
    u575: popcorn.PartDescription,
) -> None:
    m, host, path = pty_machine(UsbHostOptions(dtr=False, rts=False), u575)
    cdc = host.cdc()
    for _ in range(6):
        fd = os.open(path, os.O_RDWR | os.O_NOCTTY)
        settle(m)
        assert cdc.dtr
        os.close(fd)
        settle(m)
        assert not cdc.dtr
    assert line_states(host) == [0, *([3, 0] * 6)]
    link = usb_link_of(host.cdc())
    assert [id for id in range(1, 200) if link.take_result(id) is not None] == []
    m.board.close()


def test_a_cdc_pty_quick_open_and_close_in_one_slice_shows_both_edges(
    u575: popcorn.PartDescription,
) -> None:
    m, host, path = pty_machine(UsbHostOptions(dtr=False, rts=False), u575)
    os.close(os.open(path, os.O_RDWR | os.O_NOCTTY))
    settle(m)
    assert (host.cdc().dtr, line_states(host)) == (False, [0, 3, 0])
    m.board.close()


def test_a_tool_that_opens_the_cdc_pty_once_configured_gets_dtr(
    u575: popcorn.PartDescription,
) -> None:
    m = usb_machine(u575, UsbHostOptions(dtr=False, rts=False))
    host = m.periph.OTG_FS.host
    path = m.board.pty("OTG_FS")
    with pytest.raises(OSError) as early:
        os.open(path, os.O_RDWR | os.O_NOCTTY)
    assert early.value.errno == errno.EIO
    asyncio.run(host.wait_configured(for_=s(2)))
    settle(m)
    fd = os.open(path, os.O_RDWR | os.O_NOCTTY)
    run_until_dtr(m, host.cdc(), True)
    assert (host.cdc().dtr, host.cdc().rts) == (True, True)
    assert line_states(host) == [0, 3]
    os.close(fd)
    settle(m)
    assert line_states(host) == [0, 3, 0]
    m.board.close()


def test_a_restore_while_a_tool_holds_the_cdc_pty_raises_dtr_again(
    u575: popcorn.PartDescription,
) -> None:
    m, host, path = pty_machine(UsbHostOptions(dtr=False, rts=False), u575)
    cdc = host.cdc()
    early = m.snapshot()
    fd = os.open(path, os.O_RDWR | os.O_NOCTTY)
    settle(m)
    assert cdc.dtr
    m.restore(early)
    assert not cdc.dtr
    run_until_dtr(m, cdc, True)
    assert (cdc.dtr, cdc.rts) == (True, True)
    os.close(fd)
    settle(m)
    assert not cdc.dtr
    m.board.close()


def test_a_restore_with_no_tool_holding_the_cdc_pty_sends_nothing(
    u575: popcorn.PartDescription,
) -> None:
    m, host, _ = pty_machine(UsbHostOptions(dtr=False, rts=False), u575)
    early = m.snapshot()
    settle(m)
    m.restore(early)
    settle(m)
    assert (host.cdc().dtr, line_states(host)) == (False, [0])
    m.board.close()


def test_a_device_change_while_a_tool_holds_the_cdc_pty_raises_dtr_again(
    u575: popcorn.PartDescription,
) -> None:
    m, host, path = pty_machine(UsbHostOptions(dtr=False, rts=False), u575)
    fd = os.open(path, os.O_RDWR | os.O_NOCTTY)
    settle(m)
    assert host.cdc().dtr
    asyncio.run(host.detach())
    asyncio.run(host.attach())
    asyncio.run(host.wait_configured(for_=s(2)))
    asyncio.run(host.cdc().wait_ready(for_=s(1)))
    run_until_dtr(m, host.cdc(), True)
    assert (host.cdc().dtr, host.cdc().rts) == (True, True)
    os.close(fd)
    settle(m)
    assert not host.cdc().dtr
    m.board.close()


def test_a_cdc_pty_holder_forked_from_the_tool_keeps_dtr_until_the_last_close(
    u575: popcorn.PartDescription,
) -> None:
    m, host, path = pty_machine(UsbHostOptions(dtr=False, rts=False), u575)
    cdc = host.cdc()
    fd = os.open(path, os.O_RDWR | os.O_NOCTTY)
    child = subprocess.Popen(["sleep", "60"], stdin=fd)
    try:
        os.close(fd)
        settle(m)
        assert cdc.dtr
        settle(m)
        assert cdc.dtr
    finally:
        child.kill()
        child.wait()
    settle(m)
    assert (cdc.dtr, line_states(host)) == (False, [0, 3, 0])
    m.board.close()


def test_a_second_tool_keeps_dtr_until_the_last_of_them_closed_the_cdc_pty(
    u575: popcorn.PartDescription,
) -> None:
    m, host, path = pty_machine(UsbHostOptions(dtr=False, rts=False), u575)
    cdc = host.cdc()
    first = os.open(path, os.O_RDWR | os.O_NOCTTY)
    second = os.open(path, os.O_RDWR | os.O_NOCTTY)
    settle(m)
    os.close(first)
    settle(m)
    assert cdc.dtr
    os.close(second)
    settle(m)
    assert (cdc.dtr, line_states(host)) == (False, [0, 3, 0])
    m.board.close()


def test_a_log_error_at_a_consuming_await_keeps_its_result(
    u575: popcorn.PartDescription,
) -> None:
    m, host = configured(u575)
    icscr1 = m.periph.RCC.RCC_ICSCR1.value
    msis_48mhz = (icscr1 & ~(0xF << 28)) | (1 << 23)
    failing = FailOnce()
    logger = logging.getLogger("popcorn")

    async def scenario() -> int:
        async with m.running():
            logger.addFilter(failing)
            await m.write((m.ref.periph.RCC.RCC_ICSCR1, msis_48mhz))
            assert failing.failed
            with pytest.raises(RuntimeError, match="filter failed"):
                m.read()
            await m.read()
            reply = await host.control(0x80, GET_DESCRIPTOR, 0x0100, 0, 18)
            assert len(reply) == 18
            (value,) = await m.read(m.ref.periph.RCC.RCC_ICSCR1)
            return value

    try:
        assert run_bounded(scenario(), HANG) == msis_48mhz
    finally:
        logger.removeFilter(failing)


def test_forgetting_on_the_links_of_a_dead_machine_does_nothing(
    u575: popcorn.PartDescription,
) -> None:
    m, host = configured(u575)
    cdc = usb_link_of(host.cdc(0))
    hid = usb_link_of(host.hid(1))
    del m, host
    gc.collect()
    cdc.forget(1)
    hid.forget(1)
    assert hid.release_written(1) is None


type Orphan = Callable[[Any], Any]

ORPHAN_OPS: dict[str, Orphan] = {
    "cdc-queued": lambda o: o.cdc.queued(),
    "cdc-send": lambda o: o.cdc.send(b"x"),
    "cdc-command-send": lambda o: o.cdc.command_send(b"x"),
    "cdc-command-line-coding": lambda o: o.cdc.command_set_line_coding(9600, 0, 0, 8),
    "cdc-line-coding": lambda o: o.cdc.set_line_coding(9600, 0, 0, 8),
    "cdc-predicate": lambda o: o.cdc.predicate_available(1),
    "hid-queued": lambda o: o.hid.queued(),
    "hid-command-write": lambda o: o.hid.command_write(b"\x01\x02"),
    "hid-command-get-report": lambda o: o.hid.command_get_report(1, 0, 4),
    "hid-get-report": lambda o: o.hid.get_report(1, 0, 4),
    "hid-write-claim": lambda o: o.hid.write_claim(),
    "hid-predicate": lambda o: o.hid.predicate_available(1),
    "usb-state": lambda o: o.usb.state(),
    "usb-control": lambda o: o.usb.control(0x80, 6, 0x100, 0, 18, b""),
    "usb-op-settled": lambda o: o.usb.op_settled(),
    "usb-op-take-result": lambda o: o.usb.op_take_result(o.ticket),
    "usb-command-control": lambda o: o.usb.command_control(o.ticket, 0x80, 6, 0x100, 0, 18, b""),
    "usb-predicate-settled": lambda o: o.usb.predicate_settled(),
    "usb-predicate-control": lambda o: o.usb.predicate_control_ended(1),
    "uac-queued": lambda o: o.uac.queued(),
    "uac-start": lambda o: o.uac.start(False),
    "uac-command-start": lambda o: o.uac.command_start(False),
    "uac-stream": lambda o: o.uac.stream(False),
    "uac-units": lambda o: o.uac.units(),
    "uac-write": lambda o: o.uac.write([0]),
    "uac-predicate": lambda o: o.uac.predicate_available(1),
}


class Orphans:
    def __init__(self, cdc: Any, hid: Any, usb: Any, uac: Any, ticket: Any) -> None:
        self.cdc, self.hid, self.usb, self.uac, self.ticket = cdc, hid, usb, uac, ticket


@pytest.fixture
def orphans(u575: popcorn.PartDescription) -> Orphans:
    m, host = configured(u575)
    usb = usb_link_of(host)
    cdc, hid, ticket = usb.cdc(0), usb.hid(0), usb.ticket()
    audio_m = audio_machine(u575)
    audio_host = audio_m.periph.OTG_FS.host
    asyncio.run(audio_host.wait_configured(for_=s(2)))
    uac = usb_link_of(audio_host).audio(0)
    watched = weakref.ref(m), weakref.ref(audio_m)
    del m, host, audio_m, audio_host
    assert all(collected(w) for w in watched)
    return Orphans(cdc, hid, usb, uac, ticket)


@pytest.mark.parametrize("op", ORPHAN_OPS)
def test_a_usb_link_kept_past_its_machine_refuses_access(orphans: Orphans, op: str) -> None:
    with pytest.raises(popcorn.ConfigError, match="a USB host whose machine still exists"):
        ORPHAN_OPS[op](orphans)


def test_a_dropped_report_write_leaves_no_result_behind(
    u575: popcorn.PartDescription,
) -> None:
    m, host = configured(u575)
    hid = host.hid()
    asyncio.run(m.run(for_=ms(20), stop_when=lambda _: hid.report_descriptor != b""))
    writing = hid.write_report(b"\x02\x55")
    del writing
    gc.collect()
    asyncio.run(m.run(for_=ms(20)))
    link = hid._link  # pyright: ignore[reportPrivateUsage]
    assert [link.take_written(write) for write in range(1, 4)] == [None, None, None]


def ready_hid(m: popcorn.Machine, host: UsbHost) -> HidStream:
    hid = host.hid()
    asyncio.run(m.run(for_=ms(20), stop_when=lambda _: hid.report_descriptor != b""))
    return hid


def test_a_dropped_stamped_report_write_leaves_its_machine_collectable(
    u575: popcorn.PartDescription,
) -> None:
    m, host = configured(u575)
    hid = ready_hid(m, host)
    writing = hid.write_report(b"\x02\x55", at=m.time + s(100))
    del writing
    gone = weakref.ref(m)
    del m, host, hid
    assert collected(gone)


def test_a_dropped_report_write_on_a_running_machine_takes_no_gil(
    u575: popcorn.PartDescription,
) -> None:
    m, host = configured(u575)
    hid = ready_hid(m, host)
    before = gil_entries(m)

    async def posted(boundary: VirtualTime) -> Pending[tuple[Any, VirtualTime]]:
        at = boundary + s(5)
        writing = hid.write_report(b"\x02\x55", at=at)
        del writing
        gc.collect()
        return m._post(None, at + ms(10))  # pyright: ignore[reportPrivateUsage]

    async def scenario() -> None:
        async with m.running():
            _, later = await stalled(m, posted)
            while not later.done():
                await asyncio.sleep(0)
            await later

    run_bounded(scenario(), HANG)
    assert gil_entries(m) == before + 1
    assert m.var("hid_led_writes").value == 1


def test_a_report_write_left_by_a_cancel_warns_of_its_failure_and_keeps_no_result(
    u575: popcorn.PartDescription, caplog: pytest.LogCaptureFixture
) -> None:
    m = usb_machine(u575, UsbHostOptions(timeout=ms(20)))
    host = m.periph.OTG_FS.host
    asyncio.run(host.wait_configured(for_=s(2)))
    hid = ready_hid(m, host)
    m.periph.OTG_FS.GAHBCFG.GINTMSK = 0
    writing = hid.write_report(b"\x02\x55", at=m.time + ms(1))

    async def cancelled() -> None:
        task = asyncio.create_task(writing)
        await asyncio.sleep(0)
        task.cancel()
        with contextlib.suppress(asyncio.CancelledError):
            await task

    asyncio.run(cancelled())
    with caplog.at_level(logging.WARNING, logger="popcorn"):
        asyncio.run(m.run(for_=ms(300)))
    ended = [
        record.getMessage() for record in caplog.records if "output report" in record.getMessage()
    ]
    assert len(ended) == 1
    assert "timed_out" in ended[0]
    link = usb_link_of(hid)
    assert [link.take_written(write) for write in range(1, 4)] == [None, None, None]


def queue_unawaited_write(m: popcorn.Machine, host: UsbHost) -> None:
    hid = ready_hid(m, host)
    m.periph.OTG_FS.GAHBCFG.GINTMSK = 0
    writing = hid.write_report(b"\x02\x55", at=m.time + ms(1))

    async def cancelled() -> None:
        task = asyncio.create_task(writing)
        await asyncio.sleep(0)
        task.cancel()
        with contextlib.suppress(asyncio.CancelledError):
            await task

    asyncio.run(cancelled())
    asyncio.run(m.run(for_=ms(5)))


def unawaited_write_in_flight(strict: bool, u575: popcorn.PartDescription) -> popcorn.Machine:
    m = usb_machine(u575, UsbHostOptions(timeout=ms(20)), strict=strict)
    host = m.periph.OTG_FS.host
    asyncio.run(host.wait_configured(for_=s(2)))
    queue_unawaited_write(m, host)
    return m


def test_an_unplug_with_an_unawaited_report_write_in_flight_warns_once(
    u575: popcorn.PartDescription, caplog: pytest.LogCaptureFixture
) -> None:
    m = unawaited_write_in_flight(False, u575)
    host = m.periph.OTG_FS.host
    with caplog.at_level(logging.WARNING, logger="popcorn"):
        asyncio.run(host.detach())
    dropped = [
        record.getMessage()
        for record in caplog.records
        if "was in flight at a detach" in record.getMessage()
    ]
    assert len(dropped) == 1
    assert "ID 2" in dropped[0]


def test_an_unplug_with_an_unawaited_report_write_in_flight_raises_under_strict(
    u575: popcorn.PartDescription,
) -> None:
    m = unawaited_write_in_flight(True, u575)
    host = m.periph.OTG_FS.host
    with pytest.raises(popcorn.ModelError) as caught:
        asyncio.run(host.detach())
    assert (caught.value.peripheral, caught.value.register) == ("OTG_FS", "host")
    assert not host.attached


class ResetSpy(Model):
    resets: ClassVar[list[popcorn.ResetKind]] = []

    @override
    def reset(self, kind: popcorn.ResetKind) -> None:
        self.resets.append(kind)


def test_a_strict_machine_reset_raises_after_every_peripheral_was_reset(
    u575: popcorn.PartDescription,
) -> None:
    m = usb_machine(u575, UsbHostOptions(timeout=ms(20)), strict=True, models={"DCMI": ResetSpy})
    host = m.periph.OTG_FS.host
    asyncio.run(host.wait_configured(for_=s(2)))
    queue_unawaited_write(m, host)
    ResetSpy.resets.clear()
    with pytest.raises(popcorn.ModelError):
        m.reset()
    assert ResetSpy.resets == [popcorn.ResetKind.POWER_ON]


def test_a_strict_unplug_leaves_the_controller_as_a_non_strict_one_does(
    u575: popcorn.PartDescription,
) -> None:
    states: list[tuple[int, int]] = []
    for strict in (False, True):
        m = unawaited_write_in_flight(strict, u575)
        host = m.periph.OTG_FS.host
        with contextlib.suppress(popcorn.ModelError):
            asyncio.run(host.detach())
        m.periph.OTG_FS.GAHBCFG.GINTMSK = 1
        asyncio.run(m.run(for_=ms(20)))
        states.append((m.periph.OTG_FS.DSTS.read(), m.periph.OTG_FS.GINTSTS.read()))
    assert states[0] == states[1]


def test_a_strict_unplug_raises_for_every_dropped_write_and_leaves_the_machine_usable(
    u575: popcorn.PartDescription, caplog: pytest.LogCaptureFixture
) -> None:
    m = unawaited_write_in_flight(True, u575)
    host = m.periph.OTG_FS.host
    with caplog.at_level(logging.WARNING, logger="popcorn"):
        for _ in range(2):
            with pytest.raises(popcorn.ModelError):
                asyncio.run(host.detach())
            assert not host.attached
            m.periph.OTG_FS.GAHBCFG.GINTMSK = 1
            asyncio.run(m.run(for_=ms(20)))
            asyncio.run(host.attach())
            asyncio.run(host.wait_configured(for_=s(2)))
            queue_unawaited_write(m, host)
    dropped = [
        record.getMessage()
        for record in caplog.records
        if "was in flight at a detach" in record.getMessage()
    ]
    assert len(dropped) == 1


def test_a_report_write_collected_on_the_machine_thread_warns_off_it(
    u575: popcorn.PartDescription, caplog: pytest.LogCaptureFixture
) -> None:
    m = usb_machine(u575, UsbHostOptions(timeout=ms(20)))
    host = m.periph.OTG_FS.host
    asyncio.run(host.wait_configured(for_=s(2)))
    hid = ready_hid(m, host)
    m.periph.OTG_FS.GAHBCFG.GINTMSK = 0
    held = [hid.write_report(b"\x02\x55")]
    asyncio.run(m.run(for_=ms(300)))

    def drop(_: object) -> bool:
        held.clear()
        return True

    with caplog.at_level(logging.WARNING, logger="popcorn"):
        asyncio.run(m.run(for_=ms(1), stop_when=drop))
    ended = [record for record in caplog.records if "output report" in record.getMessage()]
    assert [record.thread for record in ended] == [threading.get_ident()]
    assert "timed_out" in ended[0].getMessage()


SAI_ELF = ROOT / "tests" / "firmware" / "periph" / "prebuilt" / "sai_ll.elf"

EMPTY_TAKES: dict[str, tuple[Path, Callable[[popcorn.Machine], Any], str]] = {
    "uart": (BOARD_ELF, lambda m: m.periph.USART1.port, "take_frames"),
    "sai": (SAI_ELF, lambda m: m.periph.SAI1.audio("A"), "take_frames"),
    "cdc": (USB_ELF, lambda m: m.periph.OTG_FS.host.cdc(), "take_packets"),
    "hid": (USB_ELF, lambda m: m.periph.OTG_FS.host.hid(), "take_reports"),
    "mic": (AUDIO_ELF, lambda m: m.periph.OTG_FS.host.audio().mic, "take_frames"),
}


@pytest.mark.parametrize("kind", list(EMPTY_TAKES))
def test_a_take_of_a_stream_that_never_held_anything_is_empty_while_running(
    u575: popcorn.PartDescription, kind: str
) -> None:
    elf, stream_of, method = EMPTY_TAKES[kind]
    if elf in (USB_ELF, AUDIO_ELF):
        m = usb_machine(u575, UsbHostOptions(attached=False), elf)
    else:
        m = popcorn.Machine(u575, image=popcorn.Image.elf(elf))
        m.reset()
    stream = stream_of(m)
    take = getattr(stream, method)

    async def scenario() -> tuple[object, ...]:
        async with m.running():
            await m.elapse(ms(1))
            return take(), stream.available

    assert run_bounded(scenario(), HANG) == ([], 0)


def test_cdc_read_until_takes_through_the_match(u575: popcorn.PartDescription) -> None:
    m, host = configured(u575)
    cdc = host.cdc()

    async def body() -> tuple[bytes, re.Match[bytes]] | None:
        await cdc.wait_ready(for_=ms(50))
        await cdc.write(b"abc\nrest")
        return await cdc.read_until(re.compile(rb"\n"), for_=ms(50))

    found = asyncio.run(body())
    assert found is not None
    assert found[0] == b"ABC\n"
    assert found[1].end() == 4
    asyncio.run(m.run(for_=ms(5)))
    assert cdc.take() == b"REST"
    m.board.pty("OTG_FS")
    with pytest.raises(RuntimeError, match="bridged"):
        asyncio.run(cdc.read_until(re.compile(rb"x")))
    m.board.close()


def test_cdc_read_until_matches_the_shortest_prefix_of_a_packet(
    u575: popcorn.PartDescription,
) -> None:
    m, host = configured(u575)
    cdc = host.cdc()

    async def queued() -> None:
        await cdc.wait_ready(for_=ms(50))
        await cdc.write(b"123x")
        await m.run(for_=ms(5))

    start = m.snapshot()
    asyncio.run(queued())
    assert [p.data for p in cdc.take_packets()] == [b"123X"]
    m.restore(start)
    asyncio.run(queued())
    found = asyncio.run(cdc.read_until(re.compile(rb"\d+"), for_=ms(1)))
    assert found is not None
    assert found[0] == b"1"
    assert cdc.take() == b"23X"


def test_cdc_read_until_reports_bytes_the_full_queue_dropped(
    u575: popcorn.PartDescription,
) -> None:
    _, host = configured(u575)
    cdc = host.cdc()
    cdc._link.set_byte_limit(2)  # pyright: ignore[reportPrivateUsage]

    async def body() -> tuple[bytes, re.Match[bytes]] | None:
        await cdc.wait_ready(for_=ms(50))
        await cdc.write(b"abcd")
        return await cdc.read_until(re.compile(rb"z"), for_=ms(20))

    with pytest.raises(RuntimeError, match="dropped bytes"):
        asyncio.run(body())
    assert cdc.available <= 2


def test_cdc_take_equals_a_read_of_what_is_available(u575: popcorn.PartDescription) -> None:
    m, host = configured(u575)
    cdc = host.cdc()
    start = m.snapshot()

    async def exchanged() -> None:
        await cdc.write(b"abc")
        await m.run(for_=ms(20))

    asyncio.run(exchanged())
    taken = cdc.take_packets()
    assert (cdc.available, cdc.take(), cdc.take_packets()) == (0, b"", [])
    m.restore(start)
    asyncio.run(exchanged())
    assert taken == asyncio.run(cdc.read_packets(len(taken)))
    assert b"".join(p.data for p in taken) == b"ABC"
    m.restore(start)
    asyncio.run(exchanged())
    assert cdc.take() == b"ABC"


def test_cdc_take_inside_running_empties_the_queue(u575: popcorn.PartDescription) -> None:
    m, host = configured(u575)
    cdc = host.cdc()

    async def body() -> bytes:
        async with m.running():
            await cdc.write(b"abc")
            while cdc.available < 3:
                await m.elapse(ms(1))
            return cdc.take()

    assert run_bounded(body(), HANG) == b"ABC"
    assert cdc.available == 0


CDC_SENT = bytes(ord("a") + i % 26 for i in range(2000))


async def cdc_bytes_read(cdc: Any, at: VirtualTime) -> tuple[bytes, bytes]:
    first: bytes = await cdc.read(4000, deadline=at + ms(8))
    return first, await cdc.read(4000, deadline=at + ms(60))


async def cdc_packets_read(cdc: Any, at: VirtualTime) -> tuple[bytes, bytes]:
    first: list[CdcPacket] = await cdc.read_packets(100, deadline=at + ms(8))
    later: list[CdcPacket] = await cdc.read_packets(100, deadline=at + ms(60))
    assert first[-1].at <= at + ms(8) < later[0].at
    return b"".join(p.data for p in first), b"".join(p.data for p in later)


@pytest.mark.parametrize("reads", [cdc_bytes_read, cdc_packets_read])
def test_a_free_run_cdc_deadline_read_takes_what_a_parked_one_takes(
    u575: popcorn.PartDescription,
    reads: Callable[[Any, VirtualTime], Coroutine[Any, Any, tuple[bytes, bytes]]],
) -> None:
    m, host = configured(u575)
    cdc = host.cdc()
    asyncio.run(cdc.wait_ready(for_=ms(50)))
    start = m.snapshot()

    def post(at: VirtualTime) -> None:
        cdc.write(CDC_SENT, at=at + ms(1))

    async def running() -> tuple[VirtualTime, tuple[bytes, bytes]]:
        async with m.running():
            return await late_drained_read(m, post, lambda at: reads(cdc, at), ms(20))

    at, (first, later) = run_bounded(running(), HANG)
    assert first
    assert later
    assert first + later == CDC_SENT.upper()
    m.restore(start)
    post(at)
    assert asyncio.run(reads(cdc, at)) == (first, later)


def test_a_bridged_cdc_function_is_not_taken_from_python(
    u575: popcorn.PartDescription,
) -> None:
    m, host = configured(u575)
    m.board.pty("OTG_FS")
    with pytest.raises(RuntimeError, match="bridged"):
        host.cdc().take()
    with pytest.raises(RuntimeError, match="bridged"):
        host.cdc().take_packets()
    m.board.close()


def test_hid_take_reports_equals_a_read_of_what_is_available(
    u575: popcorn.PartDescription,
) -> None:
    m, host = configured(u575)
    echo = host.hid(1)
    asyncio.run(echo.wait_ready(for_=ms(50)))
    start = m.snapshot()

    async def exchanged() -> None:
        await echo.write_report(b"\x00\x0f")
        await m.run(for_=ms(20))

    asyncio.run(exchanged())
    taken = echo.take_reports()
    assert [r.data for r in taken] == [b"\xf0"]
    assert (echo.available, echo.take_reports()) == (0, [])
    m.restore(start)
    asyncio.run(exchanged())
    assert taken == asyncio.run(echo.read_reports(echo.available))


def test_mic_take_frames_equals_a_read_of_what_is_available(
    u575: popcorn.PartDescription,
) -> None:
    m = audio_machine(u575)
    audio = m.periph.OTG_FS.host.audio()

    async def started() -> None:
        await audio.wait_ready(for_=s(2))
        await audio.mic.start()

    asyncio.run(started())
    start = m.snapshot()
    asyncio.run(m.run(for_=ms(5)))
    taken = audio.mic.take_frames()
    assert len(taken) >= 4
    assert (audio.mic.available, audio.mic.take_frames()) == (0, [])
    m.restore(start)
    asyncio.run(m.run(for_=ms(5)))
    assert taken == asyncio.run(audio.mic.read_frames(audio.mic.available))


def test_a_free_run_hid_deadline_read_takes_what_a_parked_one_takes(
    u575: popcorn.PartDescription,
) -> None:
    m, host = configured(u575)
    echo = host.hid(1)
    asyncio.run(echo.wait_ready(for_=ms(50)))
    start = m.snapshot()

    def post(at: VirtualTime) -> None:
        for index in range(20):
            echo.write_report(bytes([0, index & 0x0F]), at=at + us(1000 + 1000 * index))

    async def reads(at: VirtualTime) -> tuple[list[HidReport], list[HidReport]]:
        first = await echo.read_reports(100, deadline=at + ms(8))
        return first, await echo.read_reports(100, deadline=at + ms(60))

    async def running() -> tuple[VirtualTime, tuple[list[HidReport], list[HidReport]]]:
        async with m.running():
            return await late_drained_read(m, post, reads, ms(14))

    at, (first, later) = run_bounded(running(), HANG)
    assert first
    assert later
    assert first[-1].at <= at + ms(9)
    assert at + ms(8) < later[0].at
    assert len(first) + len(later) == 20
    m.restore(start)
    post(at)
    assert asyncio.run(reads(at)) == (first, later)


async def parked_to(m: popcorn.Machine, at: VirtualTime) -> None:
    """Run a parked machine to the instruction boundary `at`, which a free run held at.

    `run(for_=)` stops at the end of the block running at its deadline, past `at` when the free
    run's boundary fell inside a block, by under 512 instruction times, 128 us at the 4 MHz this
    firmware runs at. So run to 200 us before `at`, then step single instructions. A step past
    `at` or stopping IDLE started in WFI: undo it and sleep to `at`, where an idle core stops
    exactly. Any other step stops with BUDGET, so a step that makes no progress fails."""
    if at - m.time > us(200):
        await m.run(for_=at - m.time - us(200))
    while m.time < at:
        before = m.snapshot()
        stop = await m.step()
        if m.time > at or stop.reason is StopReason.IDLE:
            m.restore(before)
            await m.run(for_=at - m.time)
        else:
            assert stop.reason is StopReason.BUDGET, stop


def test_a_free_run_mic_deadline_read_takes_what_a_parked_one_takes(
    u575: popcorn.PartDescription,
) -> None:
    m = audio_machine(u575)
    mic = m.periph.OTG_FS.host.audio().mic

    async def started() -> None:
        await m.periph.OTG_FS.host.audio().wait_ready(for_=s(2))
        await mic.start()

    asyncio.run(started())
    start = m.snapshot()

    async def reads(at: VirtualTime) -> tuple[list[UacFrame], list[UacFrame]]:
        first = await mic.read_frames(1000, deadline=at + ms(8))
        return first, await mic.read_frames(1000, deadline=at + ms(16))

    taken: list[UacFrame] = []

    async def running() -> tuple[VirtualTime, tuple[list[UacFrame], list[UacFrame]]]:
        async with m.running():
            return await late_drained_read(
                m, lambda _: taken.extend(mic.take_frames()), reads, ms(12)
            )

    at, (first, later) = run_bounded(running(), HANG)
    assert first
    assert later
    assert at < first[0].at
    assert first[-1].at <= at + ms(9)
    assert at + ms(8) < later[0].at
    m.restore(start)
    asyncio.run(parked_to(m, at))
    assert m.time == at
    queued = [frame for frame in mic.take_frames() if not taken or taken[-1].at < frame.at]
    assert len(queued) <= 1
    parked_first, parked_later = asyncio.run(reads(at))
    assert (queued + parked_first, parked_later) == (first, later)


type Bounded = Callable[[Any, dict[str, Any]], Coroutine[Any, Any, object]]

USB_WAITS: dict[str, tuple[Path, Callable[[UsbHost], Any], Bounded]] = {
    "cdc-read": (USB_ELF, UsbHost.cdc, lambda cdc, bound: cdc.read(1, **bound)),
    "cdc-read-packets": (USB_ELF, UsbHost.cdc, lambda cdc, bound: cdc.read_packets(1, **bound)),
    "cdc-ready": (USB_ELF, UsbHost.cdc, lambda cdc, bound: cdc.wait_ready(**bound)),
    "hid-ready": (USB_ELF, UsbHost.hid, lambda hid, bound: hid.wait_ready(**bound)),
    "hid-read-reports": (USB_ELF, UsbHost.hid, lambda hid, bound: hid.read_reports(1, **bound)),
    "configured": (USB_ELF, lambda host: host, lambda host, bound: host.wait_configured(**bound)),
    "audio-ready": (AUDIO_ELF, UsbHost.audio, lambda audio, bound: audio.wait_ready(**bound)),
    "speaker-drain": (
        AUDIO_ELF,
        lambda host: host.audio().speaker,
        lambda speaker, bound: speaker.drain(**bound),
    ),
    "mic-read-frames": (
        AUDIO_ELF,
        lambda host: host.audio().mic,
        lambda mic, bound: mic.read_frames(1, **bound),
    ),
}


@pytest.mark.parametrize("kind", list(USB_WAITS))
def test_a_usb_wait_with_a_past_deadline_runs_nothing(
    u575: popcorn.PartDescription, kind: str
) -> None:
    elf, stream_of, wait = USB_WAITS[kind]
    m = usb_machine(u575, elf=elf)
    asyncio.run(m.run(for_=ms(1)))
    stream = stream_of(m.periph.OTG_FS.host)
    before = m.instructions
    with contextlib.suppress(popcorn.UsbTimeout):
        assert asyncio.run(wait(stream, {"deadline": VirtualTime(0)})) in (None, b"", [])
    assert m.instructions == before


@pytest.mark.parametrize("kind", list(USB_WAITS))
def test_a_usb_wait_with_a_past_deadline_ends_at_once_while_running(
    u575: popcorn.PartDescription, kind: str
) -> None:
    elf, stream_of, wait = USB_WAITS[kind]
    m = usb_machine(u575, UsbHostOptions(attached=False), elf)
    stream = stream_of(m.periph.OTG_FS.host)

    async def scenario() -> object:
        async with m.running():
            past = await m.now()
            with contextlib.suppress(popcorn.UsbTimeout):
                return await wait(stream, {"deadline": past})
        return None

    assert run_bounded(scenario(), HANG) in (None, b"", [])


@pytest.mark.parametrize("kind", [kind for kind in USB_WAITS if kind != "speaker-drain"])
def test_a_usb_wait_with_a_deadline_stops_there_while_running(
    u575: popcorn.PartDescription, kind: str
) -> None:
    elf, stream_of, wait = USB_WAITS[kind]
    m = usb_machine(u575, UsbHostOptions(attached=False), elf)
    stream = stream_of(m.periph.OTG_FS.host)

    async def scenario() -> tuple[VirtualTime, VirtualTime]:
        async with m.running():
            start = await m.now()
            with contextlib.suppress(popcorn.UsbTimeout):
                await wait(stream, {"deadline": start + ms(2)})
            return start, await m.now()

    start, after = run_bounded(scenario(), HANG)
    assert after >= start + ms(2)


@pytest.mark.parametrize("kind", list(USB_WAITS))
def test_a_usb_wait_refuses_both_for_and_deadline(u575: popcorn.PartDescription, kind: str) -> None:
    elf, stream_of, wait = USB_WAITS[kind]
    m = usb_machine(u575, elf=elf)
    stream = stream_of(m.periph.OTG_FS.host)
    before = m.instructions
    with pytest.raises(TypeError, match="exclusive"):
        asyncio.run(wait(stream, {"for_": ms(1), "deadline": m.time}))
    assert m.instructions == before


def open_error(path: str) -> int:
    try:
        os.close(os.open(path, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK))
    except OSError as refused:
        assert refused.errno is not None
        return refused.errno
    return 0


def io_errors(fd: int) -> tuple[int, int]:
    errors: list[int] = []
    for call in (lambda: os.read(fd, 16), lambda: os.write(fd, b"x")):
        try:
            call()
            errors.append(0)
        except OSError as failed:
            assert failed.errno is not None
            errors.append(failed.errno)
    return errors[0], errors[1]


def hang_up_leg(m: popcorn.Machine, host: UsbHost, path: str, cause: Callable[[], None]) -> None:
    held = os.open(path, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
    assert io_errors(held) == (errno.EAGAIN, 0)
    cause()
    asyncio.run(m.run(for_=ms(1)))
    assert io_errors(held) == (errno.EIO, errno.EIO)
    assert open_error(path) == errno.EIO
    asyncio.run(host.wait_configured(for_=s(2)))
    asyncio.run(m.run(for_=ms(5)))
    assert open_error(path) == 0
    reading, writing = io_errors(held)
    assert (reading in (0, errno.EAGAIN), writing) == (True, 0)
    os.close(held)
    m.board.close()


def test_a_detach_and_an_attach_hang_up_the_cdc_pty_until_the_firmware_enumerates(
    u575: popcorn.PartDescription,
) -> None:
    m, host, path = pty_machine(UsbHostOptions(), u575)

    def cause() -> None:
        asyncio.run(host.detach())
        asyncio.run(host.attach())

    hang_up_leg(m, host, path, cause)


def test_an_mcu_reset_hangs_up_the_cdc_pty_until_the_firmware_enumerates_again(
    u575: popcorn.PartDescription,
) -> None:
    m, host, path = pty_machine(UsbHostOptions(), u575)
    hang_up_leg(m, host, path, lambda: m.reset(popcorn.ResetKind.SOFTWARE))


def test_a_firmware_soft_disconnect_hangs_up_the_cdc_pty(
    u575: popcorn.PartDescription,
) -> None:
    m, host, path = pty_machine(UsbHostOptions(), u575)
    held = os.open(path, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)

    m.periph.OTG_FS.DCTL.SDIS = 1
    asyncio.run(m.run(for_=ms(5)))
    assert host.state is UsbState.DETACHED
    assert io_errors(held) == (errno.EIO, errno.EIO)
    assert open_error(path) == errno.EIO

    m.periph.OTG_FS.DCTL.SDIS = 0
    asyncio.run(host.wait_configured(for_=s(2)))
    asyncio.run(m.run(for_=ms(5)))
    assert open_error(path) == 0
    os.close(held)
    m.board.close()


def test_a_restore_into_a_bound_machine_leaves_a_held_cdc_pty_descriptor_working(
    u575: popcorn.PartDescription,
) -> None:
    m, _, path = pty_machine(UsbHostOptions(), u575)
    saved = m.snapshot()
    held = os.open(path, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
    m.restore(saved)
    settle(m)
    assert io_errors(held) == (errno.EAGAIN, 0)
    os.close(held)
    m.board.close()


def test_a_cdc_pty_refuses_opens_until_the_firmware_first_enumerates(
    u575: popcorn.PartDescription,
) -> None:
    m = usb_machine(u575, UsbHostOptions())
    host = m.periph.OTG_FS.host
    path = m.board.pty("OTG_FS")
    assert open_error(path) == errno.EIO
    asyncio.run(host.wait_configured(for_=s(2)))
    settle(m)
    assert open_error(path) == 0
    m.board.close()


def test_a_suspend_and_a_resume_run_at_their_call_and_keep_the_device_configured(
    u575: popcorn.PartDescription,
) -> None:
    m, host = configured(u575)
    assert not host.suspended
    started = asyncio.run(host.suspend())
    assert started == m.time
    assert host.suspended
    assert host.state is UsbState.CONFIGURED
    asyncio.run(m.run(for_=ms(12)))
    resumed = asyncio.run(host.resume())
    assert resumed == m.time
    assert host.suspended
    asyncio.run(m.run(for_=ms(19)))
    assert host.suspended
    asyncio.run(m.run(for_=ms(2)))
    assert not host.suspended
    assert host.state is UsbState.CONFIGURED
    assert asyncio.run(host.control(0x80, 8, 0, 0, 1)) == b"\x01"


def test_a_resume_waits_for_ten_ms_of_suspend(u575: popcorn.PartDescription) -> None:
    m, host = configured(u575)
    started = asyncio.run(host.suspend())
    asyncio.run(m.run(for_=ms(1)))
    resumed = asyncio.run(host.resume())
    assert resumed == started + ms(1)
    asyncio.run(m.run(for_=ms(8)))
    assert host.suspended
    cdc = host.cdc()
    asyncio.run(cdc.write(b"x"))
    asyncio.run(m.run(for_=ms(60)))
    assert not host.suspended
    assert asyncio.run(cdc.read(1, for_=ms(50))) == b"X"


@pytest.mark.parametrize(
    ("call", "needs"),
    [("suspend", "a configured and enumerated device"), ("resume", "a configured device")],
)
def test_a_suspend_or_a_resume_with_no_configured_device_raises_the_state(
    u575: popcorn.PartDescription, call: str, needs: str
) -> None:
    m = usb_machine(u575, UsbHostOptions(attached=False))
    host = m.periph.OTG_FS.host
    with pytest.raises(popcorn.UsbError, match=f"{call} needs {needs}") as caught:
        asyncio.run(getattr(host, call)())
    assert caught.value.status == "DETACHED"
    assert not host.suspended
    asyncio.run(host.attach())
    asyncio.run(m.run(for_=ms(150)))
    assert host.state is not UsbState.CONFIGURED
    with pytest.raises(popcorn.UsbError) as early:
        asyncio.run(getattr(host, call)())
    assert early.value.status == host.state.name


@pytest.mark.parametrize("call", ["suspend", "resume"])
def test_a_refused_suspend_or_resume_that_is_never_awaited_raises_nothing(
    u575: popcorn.PartDescription, call: str
) -> None:
    m = usb_machine(u575, UsbHostOptions(attached=False))
    host = m.periph.OTG_FS.host
    with warnings.catch_warnings():
        warnings.simplefilter("error")
        getattr(host, call)()
        asyncio.run(m.run(for_=ms(1)))
        gc.collect()
    assert not host.suspended


@pytest.mark.parametrize("call", ["suspend", "resume"])
def test_a_suspend_or_a_resume_before_the_time_of_a_parked_machine_raises_at_the_call(
    u575: popcorn.PartDescription, call: str
) -> None:
    m, host = configured(u575)
    with pytest.raises(ValueError):
        getattr(host, call)(at=m.time - ms(1))
    assert not host.suspended


@pytest.mark.parametrize("call", ["suspend", "resume"])
def test_a_suspend_or_a_resume_from_a_handler_raises_and_posts_nothing(
    u575: popcorn.PartDescription, call: str
) -> None:
    m, host = configured(u575)

    def predicate(_: object) -> bool:
        getattr(host, call)()
        return False

    with pytest.raises(RuntimeError, match="handler"):
        asyncio.run(m.run(for_=ms(2), stop_when=predicate))
    assert not host.suspended


def test_an_unawaited_suspend_runs_and_a_later_one_runs_at_its_time(
    u575: popcorn.PartDescription,
) -> None:
    m, host = configured(u575)
    host.suspend()
    assert host.suspended
    host.resume()
    asyncio.run(m.run(for_=ms(40)))
    assert not host.suspended

    at = m.time + ms(5)

    async def body() -> VirtualTime:
        async with m.running():
            return await host.suspend(at=at)

    assert asyncio.run(body()) == at
    assert host.suspended


def test_a_suspended_read_raises_while_the_machine_runs(u575: popcorn.PartDescription) -> None:
    m, host = configured(u575)

    async def body() -> None:
        async with m.running():
            with pytest.raises(popcorn.MachineRunning):
                _ = host.suspended
            await host.suspend()
            await host.resume()

    asyncio.run(body())
    asyncio.run(m.run(for_=ms(40)))
    assert not host.suspended


def test_a_snapshot_taken_while_suspended_restores_suspended_and_resumes(
    u575: popcorn.PartDescription,
) -> None:
    m, host = configured(u575)
    cdc = host.cdc()
    asyncio.run(cdc.wait_ready(for_=ms(20)))
    asyncio.run(host.suspend())
    asyncio.run(m.run(for_=ms(15)))
    saved = m.snapshot()
    asyncio.run(host.resume())
    asyncio.run(m.run(for_=ms(40)))
    assert not host.suspended

    m.restore(saved)
    assert host.suspended
    other = usb_machine(u575, UsbHostOptions(attached=False))
    other.restore(popcorn.Snapshot.from_bytes(saved.to_bytes()))
    assert other.periph.OTG_FS.host.suspended
    asyncio.run(host.resume())
    asyncio.run(m.run(for_=ms(40)))
    asyncio.run(cdc.write(b"ok"))
    assert asyncio.run(cdc.read(2, for_=ms(50))) == b"OK"
