"""The described `CPUID` of each core, under its mask, equals what the machine's core reads."""

import json
from pathlib import Path
from typing import Any, cast

import popcorn
import pytest
from popcorn.stm32 import description, mcu
from popcorn.stm32.description._binder import to_mapping
from popcorn.stm32.description._core_peripherals import (
    CoreSources,
    build_core_peripherals,
    find_core_svd,
)
from popcorn.stm32.description._errors import MissingSource
from popcorn.stm32.description._shipped import shipped_names
from popcorn.stm32.description._sources import default_search_paths

from .composed import composed

CORE_DIR = Path(description.__file__).parent / "core"
MASK = 0xFF0FFFF0

CORES = [
    ("STM32U575ZITxQ", "CM33", 0x410FD210, None),
    ("STM32H563ZITx", "CM33", 0x410FD210, None),
    ("STM32L476RGTx", "CM4", 0x410FC240, 0x410FC241),
    ("STM32L100RCTx", "CM3", 0x410FC230, 0x412FC230),
    ("STM32L151RCTx", "CM3", 0x410FC230, 0x412FC230),
    ("STM32L152RCTx", "CM3", 0x410FC230, 0x412FC230),
    ("STM32L162ZDTx", "CM3", 0x410FC230, 0x412FC230),
]


def _scb(core_peripherals: list[dict[str, Any]]) -> dict[str, Any]:
    return next(p for p in core_peripherals if p["name"] == "SCB")


def _shipped(name: str, _cpu: str) -> dict[str, Any]:
    return _scb(json.loads(composed(name))["core_peripherals"])


def _built(name: str, cpu: str) -> dict[str, Any]:
    try:
        svd = find_core_svd(cpu, default_search_paths().svd_dirs)
    except MissingSource as error:
        pytest.skip(f"no ST core SVD: {error}")
    sources = CoreSources(
        svd=svd,
        trace=CORE_DIR / f"Cortex-M-trace-{cpu}.svd",
        patches=[CORE_DIR / f"{cpu}_patches.toml"],
    )
    return _scb(cast(list[dict[str, Any]], to_mapping(build_core_peripherals(cpu, sources))))


@pytest.mark.parametrize("origin", ["shipped", "built"])
@pytest.mark.parametrize(("name", "cpu", "reset", "full"), CORES)
def test_the_described_cpuid_under_its_mask_equals_the_word_the_machine_reads(
    origin: str, name: str, cpu: str, reset: int, full: int | None
) -> None:
    scb = (_shipped if origin == "shipped" else _built)(name, cpu)
    described = [r for r in scb["registers"] if r["name"].startswith("CPUID")]
    assert described
    m = popcorn.Machine(mcu(name))
    m.reset()
    for register in described:
        assert (register["reset"], register["reset_mask"]) == (reset, MASK), register["name"]
        if register["name"] == "CPUID_NS":
            continue
        read = m.mem.u32[scb["base"] + register["offset"]]
        assert read & register["reset_mask"] == register["reset"] & register["reset_mask"]
        if full is not None:
            assert read == full


REVISIONS = {"STM32U5": "r0p1", "STM32H5": "r0p0", "STM32L4": "r0p1", "STM32L1": "r2p0"}


def _first_part_of_each_line() -> list[str]:
    first: dict[str, str] = {}
    for name in shipped_names():
        first.setdefault(name[:9], name)
    return sorted(first.values())


@pytest.mark.parametrize("name", _first_part_of_each_line())
def test_the_core_revision_of_a_part_of_each_line_is_the_one_the_manual_or_the_svd_gives(
    name: str,
) -> None:
    expected = next(rev for prefix, rev in REVISIONS.items() if name.startswith(prefix))
    assert json.loads(composed(name))["core"]["revision"] == expected
