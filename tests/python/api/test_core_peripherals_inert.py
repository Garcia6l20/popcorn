"""The `core_peripherals` of a description change no machine behaviour."""

from __future__ import annotations

import asyncio
import json
from typing import Any

import popcorn
import pytest
from popcorn.units import ms

from .conftest import CORE_FIRMWARE, M33_JSON, StorageModel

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
