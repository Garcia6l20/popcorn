"""The shipped STM32U575 and STM32U585 layers give FDCAN1 lines 39 and 40, TIM17 alone line 71."""

import json
from typing import Any, cast

import pytest
from popcorn.stm32.description._shipped import shipped_names

from .composed import composed

PARTS = [n for n in shipped_names() if n.startswith(("STM32U575", "STM32U585"))]


def _irqs(part: str) -> dict[str, list[tuple[int, str]]]:
    peripherals = cast(list[dict[str, Any]], json.loads(composed(part))["peripherals"])
    return {p["name"]: [(line["number"], line["name"]) for line in p["irqs"]] for p in peripherals}


@pytest.mark.parametrize("part", PARTS)
def test_the_shipped_fdcan1_owns_lines_39_and_40(part: str) -> None:
    irqs = _irqs(part)
    assert irqs["FDCAN1"] == [(39, "IT0"), (40, "IT1")]
    assert irqs["FDCAN1_RAM"] == []
    assert irqs["SEC_FDCAN1"] == []
    assert irqs["SEC_FDCAN1_RAM"] == []


@pytest.mark.parametrize("part", PARTS)
def test_the_shipped_tim17_alone_owns_line_71(part: str) -> None:
    irqs = _irqs(part)
    assert irqs["TIM17"] == [(71, "IRQ")]
    holders = [name for name, lines in irqs.items() if any(n == 71 for n, _ in lines)]
    assert holders == ["TIM17"]
