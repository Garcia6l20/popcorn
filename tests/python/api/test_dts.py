"""The STM32H5 DTS: a measurement follows the die temperature of the machine."""

from pathlib import Path

import popcorn
import pytest
from popcorn.stm32 import mcu, support
from popcorn.units import ms, us

PART = "STM32H573AIIx"
ELF = Path(__file__).parents[2] / "firmware" / "periph" / "prebuilt" / "h573" / "rcc_ll.elf"
PTAT_HZ = 724_000
RAMP = 2140
PCLK_HZ = 32_000_000


def machine() -> popcorn.Machine:
    m = popcorn.MachineDescription(part=PART, images=[popcorn.Elf(ELF)]).machine()
    m.reset()
    m.reg.pc = m.sym("idle")
    m.periph.RCC.APB1HENR.DTSEN = 1
    return m


def count(celsius: float, smp: int = 15) -> int:
    return int(PCLK_HZ * smp // (PTAT_HZ + RAMP * (celsius - 30)))


async def measure(m: popcorn.Machine) -> int:
    dts = m.periph.DTS
    dts.CFGR1.write(1 | (15 << 16) | (64 << 24))
    await m.run(for_=us(150))
    dts.CFGR1.write(1 | 1 << 4 | (15 << 16) | (64 << 24))
    await m.run(for_=us(400))
    dts.CFGR1.write(1 | (15 << 16) | (64 << 24))
    return dts.DR.read()


def test_the_dts_has_a_builtin_model() -> None:
    assert {p.name: p.model for p in support(mcu(PART))}["DTS"] == "builtin"


def test_the_factory_registers_read_the_measured_values() -> None:
    m = machine()
    assert m.periph.DTS.T0VALR1.read() == 0x1C48
    assert m.periph.DTS.RAMPVALR.read() == 0x085C


async def test_dr_follows_the_default_die_temperature() -> None:
    m = machine()
    assert await measure(m) == 662


@pytest.mark.parametrize("celsius", [-20.0, 25.0, 85.0, 130.0])
async def test_dr_follows_the_temperature_set_through_the_analog_view(celsius: float) -> None:
    m = machine()
    m.analog.temperature = celsius
    assert await measure(m) == count(celsius)


async def test_the_dts_alias_sets_the_same_temperature() -> None:
    m = machine()
    m.periph.DTS.temperature = 105.0
    assert m.analog.temperature == 105.0
    assert await measure(m) == count(105.0)


async def test_the_temperature_set_from_a_posted_call_reaches_the_next_measurement() -> None:
    m = machine()

    def hot() -> None:
        m.analog.temperature = 125.0

    m.loop.post(hot, at=m.time + ms(1))
    await m.run(for_=ms(2))
    assert await measure(m) == count(125.0)
