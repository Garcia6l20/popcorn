"""Runs the C++ test firmware of tests/firmware/image/cxx_names.cpp, built four ways."""

from __future__ import annotations

import asyncio
from pathlib import Path

import popcorn
import pytest

PREBUILT = Path(__file__).parents[3] / "tests" / "firmware" / "image" / "prebuilt"


@pytest.mark.parametrize("variant", ["debug", "nolto", "release", "oz"])
def test_cxx_names_firmware_runs_to_its_breakpoint(
    m33: popcorn.PartDescription, variant: str
) -> None:
    m = popcorn.Machine(m33, image=popcorn.Image.elf(PREBUILT / f"cxx-names-{variant}.elf"))
    m.reset()
    stop = asyncio.run(m.run(budget=100_000))
    assert stop.reason is popcorn.StopReason.USER
    assert stop.location.symbol == "Reset_Handler"
