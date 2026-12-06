"""The `core_peripherals` of a description change no machine behaviour."""

from __future__ import annotations

import asyncio
import json
from typing import Any

import popcorn
import pytest
from popcorn.stm32.description import description_path
from popcorn.units import ms

from .conftest import CORE_FIRMWARE, M33_JSON, ROOT, StorageModel

SRAM = 0x2000_0000
TESTDEV = 0x4001_0000


def _register(name: str, offset: int) -> dict[str, Any]:
    return {
        "name": name,
        "offset": offset,
        "width": 32,
        "reset": 0,
        "reset_mask": 0,
        "acc": "read_write",
        "fields": [
            {
                "name": "VAL",
                "lsb": 0,
                "width": 32,
                "acc": "read_write",
                "on_write": "modify",
                "on_read": "none",
            }
        ],
    }


def _block(name: str, base: int, register: str) -> dict[str, Any]:
    return {
        "name": name,
        "ip": name,
        "ip_version": "",
        "base": base,
        "size": 0x400,
        "registers": [_register(register, 0)],
        "cross_rules": [],
        "irqs": [],
    }


SYNTHETIC = [_block("NVIC", 0xE000_E100, "ISER0"), _block("SYST", 0xE000_E010, "CSR_S")]


def _description(
    core_peripherals: list[dict[str, Any]], peripherals: list[dict[str, Any]] | None = None
) -> popcorn.PartDescription:
    raw = json.loads(M33_JSON.read_text())
    raw["core_peripherals"] = core_peripherals
    raw["peripherals"] = [*raw["peripherals"], *(peripherals or [])]
    return popcorn.parse_description(json.dumps(raw), "inert.json")


async def _outcome(description: popcorn.PartDescription, strict: bool) -> tuple[object, ...]:
    m = popcorn.Machine(
        description,
        image=popcorn.Image.elf(CORE_FIRMWARE / "b7_call.elf"),
        models={"TESTDEV": StorageModel},
        strict_peripherals=strict,
    )
    registers = next(p for p in description.peripherals if p.name == "TESTDEV").registers
    m.reset()
    stop = await m.run(for_=ms(10), budget=10**9)
    return (
        stop.reason,
        stop.pc,
        stop.instructions,
        stop.time.ps,
        m.instructions,
        m.mem.read(SRAM, 0x10000),
        [m.mem.u32[TESTDEV + register.offset] for register in registers],
    )


@pytest.mark.parametrize("strict", [False, True], ids=["lenient", "strict"])
def test_a_machine_over_a_description_with_core_peripherals_runs_the_same(strict: bool) -> None:
    empty = _description([])
    listed = _description(SYNTHETIC)
    assert popcorn.description_digest(empty) != popcorn.description_digest(listed)
    reference = asyncio.run(_outcome(empty, strict))
    assert reference[2] != 0
    assert asyncio.run(_outcome(listed, strict)) == reference


def test_the_same_blocks_among_the_peripherals_make_the_machine_refuse_to_build() -> None:
    with pytest.raises(popcorn.ConfigError) as caught:
        popcorn.Machine(
            _description([], SYNTHETIC), image=popcorn.Image.elf(CORE_FIRMWARE / "b7_call.elf")
        )
    assert caught.value.key == "peripherals.NVIC"
    assert "0xe000e000-0xe000efff" in str(caught.value)


IRQ_LL = ROOT / "tests" / "firmware" / "periph" / "prebuilt" / "irq_ll.elf"
VENDOR = ("GPIOA", "TIM6", "USART1", "RCC")


def _shipped_u575(*, core_list: bool) -> popcorn.PartDescription:
    raw = json.loads(description_path("STM32U575QGIx").read_text())
    assert raw["core_peripherals"]
    if not core_list:
        raw["core_peripherals"] = []
    return popcorn.parse_description(json.dumps(raw), "u575.json")


async def _shipped_outcome(
    description: popcorn.PartDescription, strict: bool
) -> tuple[object, ...]:
    m = popcorn.Machine(description, image=popcorn.Image.elf(IRQ_LL), strict_peripherals=strict)
    m.reset()
    m.var("irq_period_cycles").value = 1600
    m.var("irq_stores").value = 0
    m.reg.pc = m.sym("irq_wfi")
    stop = await m.run(for_=ms(5), budget=10**8)
    registers = [
        m.mem.u32[peripheral.base + register.offset]
        for peripheral in description.peripherals
        if peripheral.name in VENDOR
        for register in peripheral.registers
        if register.width == 32
    ]
    return (
        stop.reason,
        stop.pc,
        stop.instructions,
        stop.time.ps,
        m.mem.read(SRAM, 0x10000),
        registers,
    )


@pytest.mark.parametrize("strict", [False, True], ids=["lenient", "strict"])
def test_a_shipped_u575_runs_the_same_with_its_core_peripherals_emptied(strict: bool) -> None:
    emptied = _shipped_u575(core_list=False)
    shipped = _shipped_u575(core_list=True)
    assert popcorn.description_digest(emptied) != popcorn.description_digest(shipped)
    reference = asyncio.run(_shipped_outcome(emptied, strict))
    assert reference[2] != 0
    assert asyncio.run(_shipped_outcome(shipped, strict)) == reference


def test_the_peripheral_views_of_a_shipped_u575_hold_no_core_block() -> None:
    m = popcorn.Machine(_shipped_u575(core_list=True))
    assert hasattr(m.periph, "USART1")
    assert not any(hasattr(m.periph, block) for block in ("NVIC", "SYST", "SCB", "DCB", "MPU"))


L4_SMOKE = ROOT / "tests" / "firmware" / "periph" / "prebuilt" / "l476" / "l4_smoke.elf"


def _shipped_l476(*, core_list: bool) -> popcorn.PartDescription:
    raw = json.loads(description_path("STM32L476RCTx").read_text())
    assert raw["core_peripherals"]
    if not core_list:
        raw["core_peripherals"] = []
    return popcorn.parse_description(json.dumps(raw), "l476.json")


async def _l476_outcome(description: popcorn.PartDescription, strict: bool) -> tuple[object, ...]:
    m = popcorn.Machine(description, image=popcorn.Image.elf(L4_SMOKE), strict_peripherals=strict)
    m.reset()
    stop = await m.run(for_=ms(5), budget=10**8)
    registers = [
        m.mem.u32[peripheral.base + register.offset]
        for peripheral in description.peripherals
        if peripheral.name in VENDOR
        for register in peripheral.registers
        if register.width == 32
    ]
    return (
        stop.reason,
        stop.pc,
        stop.instructions,
        stop.time.ps,
        m.mem.read(SRAM, 0x10000),
        registers,
    )


@pytest.mark.parametrize("strict", [False, True], ids=["lenient", "strict"])
def test_a_shipped_l476_runs_the_same_with_its_core_peripherals_emptied(strict: bool) -> None:
    emptied = _shipped_l476(core_list=False)
    shipped = _shipped_l476(core_list=True)
    assert popcorn.description_digest(emptied) != popcorn.description_digest(shipped)
    reference = asyncio.run(_l476_outcome(emptied, strict))
    assert reference[2] != 0
    assert asyncio.run(_l476_outcome(shipped, strict)) == reference


def test_the_peripheral_views_of_a_shipped_l476_hold_no_core_block() -> None:
    m = popcorn.Machine(_shipped_l476(core_list=True))
    assert hasattr(m.periph, "USART1")
    assert not any(hasattr(m.periph, block) for block in ("NVIC", "SYST", "SCB", "DCB", "MPU"))


L1_SMOKE = ROOT / "tests" / "firmware" / "periph" / "prebuilt" / "l152xe" / "l1_smoke.elf"


def _shipped_l152(*, core_list: bool) -> popcorn.PartDescription:
    raw = json.loads(description_path("STM32L152RETx").read_text())
    assert raw["core_peripherals"]
    if not core_list:
        raw["core_peripherals"] = []
    return popcorn.parse_description(json.dumps(raw), "l152.json")


async def _l152_outcome(description: popcorn.PartDescription, strict: bool) -> tuple[object, ...]:
    m = popcorn.Machine(description, image=popcorn.Image.elf(L1_SMOKE), strict_peripherals=strict)
    m.reset()
    stop = await m.run(for_=ms(5), budget=10**8)
    registers = [
        m.mem.u32[peripheral.base + register.offset]
        for peripheral in description.peripherals
        if peripheral.name in VENDOR
        for register in peripheral.registers
        if register.width == 32
    ]
    return (
        stop.reason,
        stop.pc,
        stop.instructions,
        stop.time.ps,
        m.mem.read(SRAM, 0x10000),
        registers,
    )


@pytest.mark.parametrize("strict", [False, True], ids=["lenient", "strict"])
def test_a_shipped_l152_runs_the_same_with_its_core_peripherals_emptied(strict: bool) -> None:
    emptied = _shipped_l152(core_list=False)
    shipped = _shipped_l152(core_list=True)
    assert popcorn.description_digest(emptied) != popcorn.description_digest(shipped)
    reference = asyncio.run(_l152_outcome(emptied, strict))
    assert reference[2] != 0
    assert asyncio.run(_l152_outcome(shipped, strict)) == reference


def test_the_peripheral_views_of_a_shipped_l152_hold_no_core_block() -> None:
    m = popcorn.Machine(_shipped_l152(core_list=True))
    assert hasattr(m.periph, "USART1")
    assert not any(hasattr(m.periph, block) for block in ("NVIC", "SYST", "SCB", "DCB", "MPU"))
