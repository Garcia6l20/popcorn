"""The local IRQ names of every shipped part: named, unique, stable across a family, pinned."""

import json
import re
from collections import defaultdict
from typing import Any, cast

import pytest
from popcorn.stm32.description._shipped import shipped_names

from .composed import composed

_UPPER_RE = re.compile(r"[A-Z_][A-Z0-9_]*")

type _Lines = list[tuple[int, str]]

PARTS = shipped_names()


def _peripherals(part: str) -> list[dict[str, Any]]:
    return cast(list[dict[str, Any]], json.loads(composed(part))["peripherals"])


def _lines(part: str) -> dict[str, _Lines]:
    return {
        p["name"]: [(line["number"], line["name"]) for line in p["irqs"]]
        for p in _peripherals(part)
    }


def _violations(part: str) -> list[str]:
    description = json.loads(composed(part))
    known = {irq["number"] for irq in description["irqs"]}
    peripherals = cast(list[dict[str, Any]], description["peripherals"])
    by_name = {p["name"]: p for p in peripherals}
    found: list[str] = []
    for peripheral in peripherals:
        names: set[str] = set()
        numbers: set[int] = set()
        for line in peripheral["irqs"]:
            where = f"{part} {peripheral['name']} {line['number']}"
            number, name = line["number"], line["name"]
            if not isinstance(number, int) or number not in known:
                found.append(f"{where}: number not in the global table")
            if number in numbers:
                found.append(f"{where}: number twice")
            numbers.add(number)
            if not isinstance(name, str) or not name:
                found.append(f"{where}: empty name")
            elif _UPPER_RE.fullmatch(name) is None:
                found.append(f"{where}: name {name!r} outside [A-Z_][A-Z0-9_]*")
            if name in names:
                found.append(f"{where}: name {name!r} twice")
            names.add(name)
        base = by_name.get(peripheral.get("alias_of") or "")
        if peripheral["irqs"] and base is not None:
            own = [line["name"] for line in peripheral["irqs"]]
            theirs = [line["name"] for line in base["irqs"]]
            if own != theirs:
                found.append(
                    f"{part} {peripheral['name']}: names {own} differ from the base {theirs}"
                )
    return found


@pytest.mark.parametrize("part", PARTS)
def test_every_peripheral_irq_of_a_shipped_part_is_named(part: str) -> None:
    assert _violations(part) == []


@pytest.mark.parametrize("part", PARTS)
def test_a_peripheral_with_one_irq_line_names_it_irq(part: str) -> None:
    single = {
        name: lines
        for name, lines in _lines(part).items()
        if len(lines) == 1 and lines[0][1] != "IRQ"
    }
    assert single == {}


@pytest.mark.timeout(120)
def test_irq_names_are_stable_across_the_parts_of_a_family() -> None:
    names: dict[tuple[str, str, int], set[str]] = defaultdict(set)
    counts: dict[tuple[str, str], set[bool]] = defaultdict(set)
    for part in PARTS:
        family = part[5:7]
        for peripheral, lines in _lines(part).items():
            counts[(family, peripheral)].add(len(lines) > 1)
            for number, name in lines:
                names[(family, peripheral, number)].add(name)
    unstable = {key: sorted(found) for key, found in names.items() if len(found) > 1}
    assert unstable == {}
    flipping = [key for key, kinds in counts.items() if len(kinds) > 1]
    assert flipping == []


_CHANNELS = [(10 + n, f"CHANNEL{n}") for n in range(1, 8)]

_TIM1_L4: _Lines = [(24, "BRK"), (25, "UP"), (26, "TRG_COM"), (27, "CC")]
_TIM1_U5: _Lines = [(41, "BRK"), (42, "UP"), (43, "TRG_COM"), (44, "CC")]

PINNED: list[tuple[str, str, _Lines]] = [
    ("STM32U575QGIx", "TIM1", _TIM1_U5),
    ("STM32U575QGIx", "FDCAN1", [(39, "IT0"), (40, "IT1")]),
    ("STM32U575QGIx", "FLASH", [(6, "IRQ")]),
    ("STM32U575QGIx", "SEC_FLASH", [(7, "IRQ")]),
    ("STM32U575QGIx", "RCC", [(9, "IRQ"), (10, "S")]),
    ("STM32L476RETx", "TIM1", _TIM1_L4),
    ("STM32L476RETx", "TIM15", [(24, "IRQ")]),
    ("STM32L476RETx", "ADC1", [(18, "IRQ")]),
    ("STM32L476RETx", "ADC2", [(18, "IRQ")]),
    ("STM32H563ZITx", "I3C", [(123, "EV"), (124, "ER")]),
    ("STM32H563ZITx", "ETH", [(106, "IRQ"), (107, "WKUP")]),
    ("STM32L152RETx", "DMA1", _CHANNELS),
]


@pytest.mark.parametrize(("part", "peripheral", "expected"), PINNED)
def test_the_survey_exceptions_and_rule_cases_hold(
    part: str, peripheral: str, expected: _Lines
) -> None:
    assert _lines(part)[peripheral] == expected


@pytest.mark.parametrize(
    ("part", "expected"),
    [
        ("STM32U575QGIx", [(11 + n, f"EXTI{n}") for n in range(16)]),
        (
            "STM32L476RETx",
            [(6 + n, f"EXTI{n}") for n in range(5)] + [(23, "EXTI9_5"), (40, "EXTI15_10")],
        ),
    ],
)
def test_exti_names_its_own_lines_after_the_reference_manual(part: str, expected: _Lines) -> None:
    lines = _lines(part)["EXTI"]
    assert all(entry in lines for entry in expected)


def test_gpdma1_names_its_sixteen_channels_after_the_manual() -> None:
    lines = _lines("STM32U575QGIx")["GPDMA1"]
    assert [name for _, name in lines] == [f"CHANNEL{n}" for n in range(16)]


@pytest.mark.parametrize(
    ("part", "foreign"),
    [
        ("STM32U575QGIx", [(1, "PVD_PVM"), (95, "FPU"), (125, "LSECSSD")]),
        ("STM32L476RETx", [(23, "EXTI9_5"), (41, "RTC_ALARM"), (64, "COMP"), (81, "FPU")]),
        ("STM32H563ZITx", [(1, "PVD_AVD"), (103, "FPU"), (118, "PKA"), (119, "CEC")]),
        ("STM32L152RETx", [(23, "EXTI9_5"), (41, "RTC_ALARM"), (42, "USB_FS_WKUP")]),
    ],
)
def test_exti_keeps_the_global_spelling_of_the_lines_it_carries_for_others(
    part: str, foreign: _Lines
) -> None:
    lines = _lines(part)["EXTI"]
    assert all(entry in lines for entry in foreign)
