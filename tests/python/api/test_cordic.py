"""The STM32U5 and STM32H5 CORDIC: a calculation ends after its cycles with the engine result."""

import math
from pathlib import Path

import popcorn
import pytest
from popcorn.stm32 import mcu, support
from popcorn.units import us

PREBUILT = Path(__file__).parents[2] / "firmware" / "periph" / "prebuilt"
PARTS = (
    ("STM32U575QGIx", PREBUILT / "rcc_ll.elf"),
    ("STM32H573AIIx", PREBUILT / "h573" / "rcc_ll.elf"),
)
Q31 = 1 << 31
RRDY = 1 << 31


def machine(part: str, elf: Path) -> popcorn.Machine:
    m = popcorn.MachineDescription(part=part, images=[popcorn.Elf(elf)]).machine()
    m.reset()
    m.reg.pc = m.sym("idle")
    m.periph.RCC.AHB1ENR.CORDICEN = 1
    return m


def q31(value: float) -> int:
    return round(value * Q31) & 0xFFFFFFFF


def signed(word: int) -> int:
    return word - (1 << 32) if word >= 1 << 31 else word


@pytest.mark.parametrize(("part", "elf"), PARTS)
def test_the_cordic_has_a_builtin_model(part: str, elf: Path) -> None:
    assert {p.name: p.model for p in support(mcu(part))}["CORDIC"] == "builtin"


@pytest.mark.parametrize(("part", "elf"), PARTS)
async def test_a_cosine_ends_after_its_cycles_and_reads_the_result(part: str, elf: Path) -> None:
    m = machine(part, elf)
    cordic = m.periph.CORDIC
    assert cordic.CSR.read() == 0x50
    cordic.CSR.write(0 | (6 << 4))
    cordic.WDATA.write(q31(0.25))
    assert cordic.CSR.read() & RRDY == 0
    await m.run(for_=us(20))
    assert cordic.CSR.read() & RRDY != 0
    result = signed(cordic.RDATA.read()) / Q31
    assert abs(result - math.cos(math.pi * 0.25)) < 2**-17


@pytest.mark.parametrize(("part", "elf"), PARTS)
async def test_a_square_root_reads_the_engine_result(part: str, elf: Path) -> None:
    m = machine(part, elf)
    cordic = m.periph.CORDIC
    cordic.CSR.write(9 | (6 << 4))
    cordic.WDATA.write(q31(0.36))
    await m.run(for_=us(20))
    assert abs(signed(cordic.RDATA.read()) / Q31 - 0.6) < 2**-17
