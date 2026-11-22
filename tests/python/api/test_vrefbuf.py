"""The VREFBUF of the STM32L4, STM32U5 and STM32H5 through the public API."""

from pathlib import Path

import popcorn
import pytest
from popcorn.stm32 import mcu, support
from popcorn.units import us

PREBUILT = Path(__file__).parents[2] / "firmware" / "periph" / "prebuilt"
ENVR = 1
HIZ = 2
VRR = 8
PARTS = (
    ("STM32U575QGIx", PREBUILT / "rcc_ll.elf", "APB3ENR", "VREFEN", 4, 0x25, 240),
    ("STM32H573AIIx", PREBUILT / "h573" / "rcc_ll.elf", "APB3ENR", "VREFEN", 4, 0x22, 500),
    ("STM32L476RCTx", PREBUILT / "l476" / "l4_rcc_ll.elf", "APB2ENR", "SYSCFGEN", 2, 0x23, 500),
)


@pytest.mark.parametrize(("part", "elf", "reg", "field", "shift", "trim", "start_us"), PARTS)
def test_the_vrefbuf_has_a_builtin_model(
    part: str, elf: Path, reg: str, field: str, shift: int, trim: int, start_us: int
) -> None:
    assert {p.name: p.model for p in support(mcu(part))}["VREFBUF"] == "builtin"


@pytest.mark.parametrize(("part", "elf", "reg", "field", "shift", "trim", "start_us"), PARTS)
async def test_vrr_rises_after_the_start_up_and_a_vrs_write_loads_its_trim(
    part: str, elf: Path, reg: str, field: str, shift: int, trim: int, start_us: int
) -> None:
    m = popcorn.MachineDescription(part=part, images=[popcorn.Elf(elf)]).machine()
    m.reset()
    m.reg.pc = m.sym("idle")
    setattr(getattr(m.periph.RCC, reg), field, 1)
    vrefbuf = m.periph.VREFBUF
    assert vrefbuf.CSR.read() == HIZ
    assert vrefbuf.CCR.read() == 0x23
    vrefbuf.CSR.write(ENVR | (1 << shift))
    assert vrefbuf.CSR.VRR == 0
    await m.run(for_=us(start_us - 20))
    assert vrefbuf.CSR.VRR == 0
    await m.run(for_=us(40))
    assert vrefbuf.CSR.read() == ENVR | (1 << shift) | VRR
    assert vrefbuf.CCR.read() == trim
