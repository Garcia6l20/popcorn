"""The STM32U5 and STM32H5 RAMCFG: registers, keys and the ECC error hook through the public API."""

from pathlib import Path

import popcorn
import pytest
from popcorn import ConfigError, ModelError
from popcorn.stm32 import mcu, support

PREBUILT = Path(__file__).parents[2] / "firmware" / "periph" / "prebuilt"
PARTS = (
    ("STM32U575QGIx", PREBUILT / "rcc_ll.elf", 0x2003_0400),
    ("STM32H573AIIx", PREBUILT / "h573" / "rcc_ll.elf", 0x2004_0400),
)
ECCE = 1
ALE = 1 << 4
SEIE = 1
DEIE = 2
SEDC = 1
DED = 2


def machine(part: str, elf: Path) -> popcorn.Machine:
    m = popcorn.MachineDescription(part=part, images=[popcorn.Elf(elf)]).machine()
    m.reset()
    m.reg.pc = m.sym("idle")
    m.periph.RCC.AHB1ENR.RAMCFGEN = 1
    return m


@pytest.mark.parametrize(("part", "elf", "address"), PARTS)
def test_the_ramcfg_has_a_builtin_model(part: str, elf: Path, address: int) -> None:
    assert {p.name: p.model for p in support(mcu(part))}["RAMCFG"] == "builtin"


@pytest.mark.parametrize(("part", "elf", "address"), PARTS)
def test_an_ecc_error_sets_its_flag_with_its_enable_and_latches_the_address(
    part: str, elf: Path, address: int
) -> None:
    m = machine(part, elf)
    ramcfg = m.periph.RAMCFG
    ramcfg.M2CR.write(ECCE | ALE)
    ramcfg.raise_ecc_error("SRAM2", address)
    assert ramcfg.M2ISR.read() == 0
    ramcfg.M2IER.write(SEIE | DEIE)
    ramcfg.raise_ecc_error("SRAM2", address)
    ramcfg.raise_ecc_error("SRAM2", address + 4, double=True)
    assert ramcfg.M2ISR.read() == SEDC | DED
    assert ramcfg.M2SEAR.read() == address
    assert ramcfg.M2DEAR.read() == address + 4
    ramcfg.M2ICR.write(SEDC)
    assert ramcfg.M2ISR.read() == DED


@pytest.mark.parametrize(("part", "elf", "address"), PARTS)
def test_the_ecc_hook_refuses_a_bad_sram_and_a_bad_address(
    part: str, elf: Path, address: int
) -> None:
    m = machine(part, elf)
    with pytest.raises(ConfigError):
        m.periph.RAMCFG.raise_ecc_error("SRAM1", address)
    with pytest.raises(ValueError, match="address"):
        m.periph.RAMCFG.raise_ecc_error("SRAM2", 1 << 32)
    with pytest.raises(ModelError):
        m.periph.RCC.raise_ecc_error("SRAM2", address)


@pytest.mark.parametrize(("part", "elf", "address"), PARTS)
def test_the_ecc_hook_does_nothing_while_ecce_is_clear(part: str, elf: Path, address: int) -> None:
    m = machine(part, elf)
    ramcfg = m.periph.RAMCFG
    ramcfg.M2CR.write(ALE)
    ramcfg.M2IER.write(SEIE | DEIE)
    ramcfg.raise_ecc_error("SRAM2", address)
    ramcfg.raise_ecc_error("SRAM2", address, double=True)
    assert ramcfg.M2ISR.read() == 0
    assert ramcfg.M2SEAR.read() == 0
