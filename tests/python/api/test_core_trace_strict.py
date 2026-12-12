"""The core serves the TPIU registers a firmware's SWO setup touches, strict or not."""

from __future__ import annotations

import asyncio
import json
import logging
import struct
from dataclasses import dataclass
from pathlib import Path

import popcorn
import pytest
from popcorn import Machine, StopReason
from popcorn.stm32 import mcu
from popcorn.stm32.description import DescriptionError, description_path

ROOT = Path(__file__).parents[3]
PERIPH = ROOT / "tests" / "firmware" / "periph" / "prebuilt"

CODE = 0x2000_2000
LDR_R2_R0 = 0x6802
STR_R1_R0 = 0x6001
BKPT = 0xBE01
KEY = 0xC5AC_CE55

ITM_STIM0 = 0xE000_0000
ITM_TER = 0xE000_0E00
ITM_TPR = 0xE000_0E40
ITM_TCR = 0xE000_0E80
ITM_LAR = 0xE000_0FB0
ITM_LSR = 0xE000_0FB4
DWT_CTRL = 0xE000_1000
DEMCR = 0xE000_EDFC
TRCENA = 1 << 24
TPIU = 0xE004_0000
TPIU_CSPSR = TPIU + 0x004
TPIU_ACPR = TPIU + 0x010
TPIU_SPPR = TPIU + 0x0F0
TPIU_FFSR = TPIU + 0x300
TPIU_FFCR = TPIU + 0x304
TPIU_PSCR = TPIU + 0x308
TPIU_TRIGGER = TPIU + 0x100
TPIU_LAR = TPIU + 0xFB0
TPIU_LSR = TPIU + 0xFB4
TPIU_DEVID = TPIU + 0xFC8
TPIU_DEVTYPE = TPIU + 0xFCC
TPIU_PIDR0 = TPIU + 0xFE0
TPIU_PIDR1 = TPIU + 0xFE4
TPIU_PIDR2 = TPIU + 0xFE8


@dataclass(frozen=True, slots=True)
class Core:
    part: str
    image: Path
    v8m: bool

    @property
    def pidr(self) -> tuple[int, int]:
        return (0x21, 0xBD) if self.v8m else (0xA1, 0xB9)


CORES = {
    "U575": Core("STM32U575QGIx", PERIPH / "rcc_ll.elf", True),
    "H563": Core("STM32H563ZITx", PERIPH / "h573" / "rcc_ll.elf", True),
    "L476": Core("STM32L476RCTx", PERIPH / "l476" / "l4_smoke.elf", False),
    "L151": Core("STM32L151C6TxA", PERIPH / "l152xe" / "l1_smoke.elf", False),
}
CORE_IDS = list(CORES)


def _machine(core: Core, *, strict: bool, trace: bool = True) -> Machine:
    try:
        description = mcu(core.part)
    except DescriptionError as error:
        pytest.skip(f"no {core.part} description: {error}")
    m = Machine(description, image=popcorn.Image.elf(core.image), strict_peripherals=strict)
    m.reset()
    if trace:
        m.mem.u32[DEMCR] = TRCENA
    return m


def _cpu(m: Machine, insn: int, address: int, value: int = 0, *, privileged: bool = True) -> int:
    m.mem.write(CODE, struct.pack("<2H", insn, BKPT))
    m.reg.r0 = address
    m.reg.r1 = value
    m.reg.r2 = 0xDEAD_BEEF
    m.reg.control = 0 if privileged else 1
    m.reg.pc = CODE
    try:
        stop = asyncio.run(m.run(budget=10))
    finally:
        m.reg.control = 0
    assert stop.reason == StopReason.USER
    return m.reg.r2


def _load(m: Machine, address: int, *, privileged: bool = True) -> int:
    return _cpu(m, LDR_R2_R0, address, privileged=privileged)


def _store(m: Machine, address: int, value: int, *, privileged: bool = True) -> None:
    _cpu(m, STR_R1_R0, address, value, privileged=privileged)


def _tpiu_warnings(caplog: pytest.LogCaptureFixture) -> list[tuple[str, int]]:
    return [
        (vars(r)["popcorn_kind"], vars(r)["popcorn_offset"])
        for r in caplog.records
        if getattr(r, "popcorn_peripheral", None) == "TPIU"
    ]


@pytest.mark.parametrize("name", CORE_IDS)
def test_a_swo_setup_runs_under_strict_and_reads_back(name: str) -> None:
    """The ITM unlock, TCR and STIM0 stores, the TPIU SPPR, ACPR and FFCR writes and the DWT CTRL
    write raise nothing, and the TPIU words read back under their masks and the ID rows of the
    core."""
    core = CORES[name]
    m = _machine(core, strict=True)
    _store(m, ITM_LAR, KEY)
    _store(m, ITM_TPR, 0x1)
    _store(m, ITM_TCR, 0x0001_0015)
    _store(m, ITM_TER, 0x1)
    _store(m, ITM_STIM0, 0x41)
    _store(m, TPIU_LAR, KEY)
    _store(m, TPIU_SPPR, 2)
    _store(m, TPIU_ACPR, 0xFFFF_FFFF)
    _store(m, TPIU_FFCR, 0x100)
    _store(m, DWT_CTRL, 1)
    assert _load(m, ITM_TER) == 0x1
    assert _load(m, ITM_TCR) & 0x10 == 0x10
    assert _load(m, TPIU_LSR) == 0
    assert _load(m, TPIU_SPPR) == 2
    assert _load(m, TPIU_ACPR) == 0x1FFF
    assert _load(m, TPIU_FFCR) == 0x100
    assert _load(m, TPIU_CSPSR) == 0x01
    assert _load(m, TPIU_FFSR) == 0x08
    assert (_load(m, TPIU_PIDR0), _load(m, TPIU_PIDR1)) == core.pidr
    assert m.mem.u32[TPIU_SPPR] == 2
    assert m.mem.u32[TPIU_PIDR0] == core.pidr[0]
    if core.v8m:
        assert _load(m, TPIU_DEVTYPE) == 0x11
        assert _load(m, TPIU_DEVID) == 0xCA1
        assert _load(m, TPIU_PIDR2) == 0x0B
    else:
        m4 = name == "L476"
        if m4:
            assert _load(m, TPIU_DEVTYPE) == 0x11
            assert _load(m, TPIU_DEVID) == 0xCA1
        unserved = (TPIU_PIDR2,) if m4 else (TPIU_DEVTYPE, TPIU_DEVID, TPIU_PIDR2)
        for register in unserved:
            with pytest.raises(popcorn.ModelError):
                _ = m.mem.u32[register]


@pytest.mark.parametrize("name", CORE_IDS)
def test_the_lock_status_reads_zero_whatever_the_lock_access_register_gets(name: str) -> None:
    """TPIU_LSR reads 0 to a privileged load after a TPIU_LAR store of 0 or the key, measured on
    the Cortex-M4 of an STM32L476, and after another value, on the other cores and to a host
    read, inferred, and a store to SPPR lands."""
    m = _machine(CORES[name], strict=True)
    assert _load(m, TPIU_LSR) == 0
    _store(m, TPIU_SPPR, 2)
    assert _load(m, TPIU_SPPR) == 2
    for word in (KEY, 0, KEY ^ 1):
        _store(m, TPIU_LAR, word)
        assert _load(m, TPIU_LSR) == 0
        assert m.mem.u32[TPIU_LSR] == 0


@pytest.mark.parametrize("name", CORE_IDS)
def test_a_host_access_does_not_see_the_itm_lock(name: str) -> None:
    """A host access stands for a debugger: ITM_LSR reads 0 to it and its ITM_LAR write changes
    nothing, DDI0553B D1.2.149 and D1.2.150, inferred for the Cortex-M4 and M3 since DDI0403E
    does not repeat them, and its writes to ITM_TCR, ITM_TER and ITM_TPR land while the lock the
    firmware set is on, inferred. The firmware's own stores are still dropped."""
    core = CORES[name]
    m = _machine(core, strict=True)
    locked = 0 if core.v8m else 0x3
    _store(m, ITM_LAR, 0x1234)
    assert _load(m, ITM_LSR) == locked
    assert m.mem.u32[ITM_LSR] == 0
    m.mem.u32[ITM_LAR] = KEY
    assert _load(m, ITM_LSR) == locked
    m.mem.u32[ITM_TCR] = 0x0007_0006
    m.mem.u32[ITM_TER] = 0xAA
    m.mem.u32[ITM_TPR] = 0x3
    assert (m.mem.u32[ITM_TCR], m.mem.u32[ITM_TER], m.mem.u32[ITM_TPR]) == (0x0007_0006, 0xAA, 3)
    _store(m, ITM_TCR, 0x0002_0002)
    _store(m, ITM_TER, 0x55)
    expected = (0x0007_0006, 0xAA) if not core.v8m else (0x0002_0002, 0x55)
    assert (m.mem.u32[ITM_TCR], m.mem.u32[ITM_TER]) == expected
    _store(m, ITM_LAR, KEY)
    assert _load(m, ITM_LSR) == (0 if core.v8m else 0x1)


@pytest.mark.parametrize("name", CORE_IDS)
def test_an_unserved_tpiu_register_raises_under_strict(name: str) -> None:
    """A store to TPIU_TRIGGER raises ModelError naming the TPIU, with no register, under strict,
    and a host read of it raises the same."""
    m = _machine(CORES[name], strict=True)
    with pytest.raises(popcorn.ModelError) as caught:
        _store(m, TPIU_TRIGGER, 1)
    assert (caught.value.peripheral, caught.value.register, caught.value.offset) == (
        "TPIU",
        "",
        0x100,
    )
    with pytest.raises(popcorn.ModelError) as host:
        _ = m.mem.u32[TPIU_TRIGGER]
    assert (host.value.peripheral, host.value.register, host.value.offset) == ("TPIU", "", 0x100)


@pytest.mark.parametrize("name", CORE_IDS)
def test_without_strict_only_the_unserved_access_warns(
    name: str, caplog: pytest.LogCaptureFixture
) -> None:
    """The served accesses log nothing, the first unserved one logs one model warning."""
    m = _machine(CORES[name], strict=False)
    with caplog.at_level(logging.WARNING, logger="popcorn"):
        _store(m, TPIU_SPPR, 2)
        assert _load(m, TPIU_SPPR) == 2
        assert _tpiu_warnings(caplog) == []
        assert _load(m, TPIU_TRIGGER) == 0
        _store(m, TPIU_TRIGGER, 1)
    assert _tpiu_warnings(caplog) == [("model_warning", 0x100)]


def _unprivileged(m: Machine, insn: int, address: int, value: int = 0) -> popcorn.Stop:
    m.mem.write(CODE, struct.pack("<2H", insn, BKPT))
    m.reg.r0 = address
    m.reg.r1 = value
    m.reg.r2 = 0xDEAD_BEEF
    m.reg.control = 1
    m.reg.pc = CODE
    try:
        return asyncio.run(m.run(budget=10))
    finally:
        m.reg.control = 0


@pytest.mark.parametrize("write", [False, True], ids=["read", "write"])
@pytest.mark.parametrize("strict", [False, True], ids=["lenient", "strict"])
@pytest.mark.parametrize("name", CORE_IDS)
def test_an_unprivileged_sppr_access_takes_a_precise_bus_fault(
    name: str, strict: bool, write: bool, caplog: pytest.LogCaptureFixture
) -> None:
    """An unprivileged TPIU access takes a precise BusFault with CFSR 0x8200 and BFAR set to the
    register, which keeps its value, with no model warning and no ModelError under strict."""
    m = _machine(CORES[name], strict=strict)
    m.mem.u32[0xE000_ED24] |= 1 << 17
    with caplog.at_level(logging.WARNING, logger="popcorn"):
        stop = (
            _unprivileged(m, STR_R1_R0, TPIU_SPPR, 2)
            if write
            else _unprivileged(m, LDR_R2_R0, TPIU_SPPR)
        )
    assert stop.reason == StopReason.FAULT
    assert stop.fault is not None
    assert stop.fault.kind is popcorn.FaultKind.BUS
    assert stop.fault.address == TPIU_SPPR
    assert m.mem.u32[0xE000_ED28] & 0xFFFF == 0x8200
    assert m.mem.u32[0xE000_ED38] == TPIU_SPPR
    assert m.reg.r2 == 0xDEAD_BEEF
    assert _tpiu_warnings(caplog) == []
    assert _load(m, TPIU_SPPR) == 0x01


UNSERVED = {
    "TRIGGER",
    "ITFTTD0",
    "ITFTTD1",
    "ITATBCTR2",
    "ITATBCTR0",
    "ITCTRL",
    "CLAIMSET",
    "CLAIMCLR",
}


def _tpiu_registers(part: str) -> list[dict[str, object]]:
    raw = json.loads(description_path(part).read_text())
    tpiu = next(block for block in raw["core_peripherals"] if block["name"] == "TPIU")
    return list(tpiu["registers"])


@pytest.mark.parametrize("name", ["U575", "H563"])
def test_the_registers_the_core_serves_match_the_described_tpiu(name: str) -> None:
    """Under strict_peripherals every word of the TPIU window that a host read does not refuse
    lies on a described register, and reads its described reset under the register's reset mask
    after a reset. TPIU_PSCR reads 0xA, inferred, where the description has 0. The
    described registers the model does not serve are exactly the list of unserved ones, so a new
    register of the description or the model is noticed. The lock registers are served and read
    zero to a debugger, their mask is 0."""
    core = CORES[name]
    m = _machine(core, strict=True)
    registers = _tpiu_registers(core.part)
    described = {int(r["offset"]): r for r in registers}  # type: ignore[call-overload]
    served: dict[int, int] = {}
    for offset in range(0, 0x1000, 4):
        try:
            served[offset] = m.mem.u32[TPIU + offset]
        except popcorn.ModelError:
            continue
    assert served
    assert set(served) <= set(described)
    unserved = {r["name"] for o, r in described.items() if o not in served}
    assert unserved == UNSERVED
    assert served.pop(0x308) == 0xA
    for offset in served:
        register = described[offset]
        mask = int(register["reset_mask"])  # type: ignore[call-overload]
        reset = int(register["reset"])  # type: ignore[call-overload]
        assert served[offset] & mask == reset & mask, register["name"]
    assert served[0xFE0] == core.pidr[0]
    assert served[0xFE4] == core.pidr[1]


@pytest.mark.parametrize("name", CORE_IDS)
def test_the_tpiu_reads_one_on_a_cortex_m33_and_zero_on_a_cortex_m4_and_m3_until_trcena_is_set(
    name: str,
) -> None:
    """With DEMCR.TRCENA clear every TPIU register of the Cortex-M33 reads 1 and a write is lost,
    measured on an STM32U575 NUCLEO-U575ZI-Q, RM0456 gives no gate and the H5 is inferred. The
    L4 and L1 parts read zero, RM0351 48.17.9 and RM0038 30.17.9."""
    core = CORES[name]
    m = _machine(core, strict=True, trace=False)
    gated = 1 if core.v8m else 0
    assert _load(m, TPIU_PIDR0) == gated
    assert _load(m, TPIU_SPPR) == gated
    _store(m, TPIU_SPPR, 2)
    assert _load(m, TPIU_SPPR) == gated
    assert m.mem.u32[TPIU_PIDR0] == gated
    if core.v8m:
        assert _load(m, TPIU_PSCR) == 1
        _store(m, TPIU_PSCR, 0x15)
    m.mem.u32[DEMCR] = TRCENA
    assert _load(m, TPIU_SPPR) == 0x01
    assert _load(m, TPIU_PIDR0) == core.pidr[0]
    if core.v8m:
        assert _load(m, TPIU_PSCR) == 0xA
