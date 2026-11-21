"""The STM32U5 and STM32H5 FMAC: the local memory buffers and the X1 write rules."""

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
YEMPTY = 1
X1FULL = 2
OVFL = 1 << 8


def machine(part: str, elf: Path) -> popcorn.Machine:
    m = popcorn.MachineDescription(part=part, images=[popcorn.Elf(elf)]).machine()
    m.reset()
    m.reg.pc = m.sym("idle")
    m.periph.RCC.AHB1ENR.FMACEN = 1
    return m


@pytest.mark.parametrize(("part", "elf"), PARTS)
def test_the_fmac_has_a_builtin_model(part: str, elf: Path) -> None:
    assert {p.name: p.model for p in support(mcu(part))}["FMAC"] == "builtin"


@pytest.mark.parametrize(("part", "elf"), PARTS)
async def test_x1_fills_flags_full_and_drops_the_write_beyond_it(part: str, elf: Path) -> None:
    m = machine(part, elf)
    fmac = m.periph.FMAC
    assert fmac.SR.read() == YEMPTY
    fmac.X1BUFCFG.write(2 << 8)
    fmac.WDATA.write(0x11)
    assert fmac.SR.read() & X1FULL == 0
    fmac.WDATA.write(0x22)
    await m.run(for_=us(5))
    assert fmac.SR.read() & X1FULL != 0
    assert fmac.SR.read() & OVFL == 0
    fmac.WDATA.write(0x33)
    assert fmac.SR.read() & OVFL != 0


@pytest.mark.parametrize(("part", "elf"), PARTS)
async def test_a_fir_gives_the_scaled_sample_through_the_registers(part: str, elf: Path) -> None:
    m = machine(part, elf)
    fmac = m.periph.FMAC
    fmac.X1BUFCFG.write(8 << 8)
    fmac.YBUFCFG.write(16 | (4 << 8))
    fmac.X2BUFCFG.write(32 | (1 << 8))
    fmac.PARAM.write((1 << 31) | (2 << 24) | 1)
    fmac.WDATA.write(0x4000)
    fmac.PARAM.write((1 << 31) | (8 << 24) | 1)
    fmac.WDATA.write(0x2000)
    await m.run(for_=us(20))
    assert fmac.SR.read() & YEMPTY == 0
    assert fmac.RDATA.read() == 0x1000
