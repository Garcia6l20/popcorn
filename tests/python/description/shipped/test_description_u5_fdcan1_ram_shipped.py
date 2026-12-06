"""The shipped STM32U575 and STM32U585 layers give FDCAN1_RAM a 1 KB window with no registers."""

import json
from typing import Any, cast

import pytest
from popcorn.stm32.description._shipped import shipped_names

from .composed import composed

PARTS = [n for n in shipped_names() if n.startswith(("STM32U575", "STM32U585"))]


def _peripherals(part: str) -> dict[str, dict[str, Any]]:
    entries = cast(list[dict[str, Any]], json.loads(composed(part))["peripherals"])
    return {p["name"]: p for p in entries}


@pytest.mark.parametrize("part", PARTS)
def test_the_shipped_message_ram_window_and_its_alias_have_no_registers(part: str) -> None:
    peripherals = _peripherals(part)
    window, alias = peripherals["FDCAN1_RAM"], peripherals["SEC_FDCAN1_RAM"]
    assert window["registers"] == []
    assert alias["registers"] == []
    assert (window["base"], window["size"], window["ip"]) == (0x4000AC00, 0x400, "FDCAN1_RAM")
    assert (alias["base"], alias["size"], alias["alias_of"]) == (0x5000AC00, 0x400, "FDCAN1_RAM")


@pytest.mark.parametrize("part", PARTS)
def test_the_shipped_fdcan1_keeps_the_37_registers(part: str) -> None:
    peripherals = _peripherals(part)
    for name in ("FDCAN1", "SEC_FDCAN1"):
        registers = cast(list[dict[str, Any]], peripherals[name]["registers"])
        assert len(registers) == 37
        assert registers[-1]["name"] == "CKDIV"
