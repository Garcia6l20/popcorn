"""The STM32U5 and STM32H5 RAMCFG: registers, keys and the ECC error hook through the public API."""

from pathlib import Path

import popcorn
import pytest
from popcorn import ConfigError, ModelError
from popcorn.stm32 import mcu, support
from popcorn.units import ps, us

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


ERASE_PARTS = (
    ("STM32U575QGIx", PREBUILT / "rcc_ll.elf", 0x2003_0000, 4_000_000),
    ("STM32H573AIIx", PREBUILT / "h573" / "rcc_ll.elf", 0x2004_0000, 32_000_000),
)
SRAMER = 1 << 8


@pytest.mark.parametrize(("part", "elf", "start", "hz"), ERASE_PARTS)
async def test_an_sram2_erase_zeroes_it_and_clears_sramer_and_srambusy(
    part: str, elf: Path, start: int, hz: int
) -> None:
    m = machine(part, elf)
    ramcfg = m.periph.RAMCFG
    for offset in (0, 0x1000, 0xFFFC):
        m.mem.u32[start + offset] = 0xA5A5_A5A5
    ramcfg.M2ERKEYR.write(0xCA)
    ramcfg.M2ERKEYR.write(0x53)
    ramcfg.M2CR.write(SRAMER)
    assert ramcfg.M2ISR.SRAMBUSY == 1
    assert [m.mem.u32[start + offset] for offset in (0, 0x1000, 0xFFFC)] == [0, 0, 0]
    await m.run(for_=ps(16384 * 1_000_000_000_000 // hz - 1_000_000))
    assert ramcfg.M2CR.SRAMER == 1
    await m.run(for_=us(5))
    assert ramcfg.M2CR.SRAMER == 0
    assert ramcfg.M2ISR.SRAMBUSY == 0


@pytest.mark.parametrize(
    "part", ["STM32U575ZITxQ", "STM32U585ZITxQ", "STM32H562RGVx", "STM32H563IIKx", "STM32H573IIKxQ"]
)
def test_the_delivery_option_bits_enable_no_ecc_and_no_reset_erase(part: str) -> None:
    flash = next(p for p in mcu(part).peripherals if p.name == "FLASH")
    register = next(r for r in flash.registers if r.name in ("OPTR", "OPTSR2_CUR"))
    names = {"SRAM2_ECC", "SRAM3_ECC", "BKPRAM_ECC", "SRAM2_RST", "SRAM1345_RST", "SRAM13_RST"}
    seen = {f.name for f in register.fields if f.name in names}
    assert {"SRAM2_ECC", "SRAM3_ECC", "BKPRAM_ECC", "SRAM2_RST"} <= seen
    for field in register.fields:
        if field.name in names:
            assert register.reset >> field.lsb & 1 == 1, field.name


@pytest.mark.parametrize(("part", "elf", "address"), PARTS)
async def test_a_cpu_write_to_a_write_protected_sram2_page_is_a_precise_bus_fault(
    part: str, elf: Path, address: int
) -> None:
    m = machine(part, elf)
    page5 = address - 0x400 + 0x1400
    m.mem.u32[page5] = 0x1122_3344
    m.mem.u32[page5 + 8] = 0x5566_7788
    m.periph.RAMCFG.M2WPR1.write(1 << 5)
    code = 0x2000_0100
    m.mem.write(code, bytes([0x01, 0x60, 0x00, 0xBE]))
    m.reg.r0 = page5 + 8
    m.reg.r1 = 0xDEAD_BEEF
    m.reg.pc = code
    await m.run(for_=us(5))
    assert m.mem.u32[0xE000_ED28] == 0x8200
    assert m.mem.u32[0xE000_ED38] == page5 + 8
    assert m.mem.u32[page5 + 8] == 0x5566_7788
    assert m.mem.u32[page5] == 0x1122_3344


@pytest.mark.parametrize(("part", "elf", "address"), PARTS)
async def test_a_cpu_write_during_a_software_erase_stops_on_the_u5_and_lands_on_the_h5(
    part: str, elf: Path, address: int
) -> None:
    m = machine(part, elf)
    ramcfg = m.periph.RAMCFG
    ramcfg.M2ERKEYR.write(0xCA)
    ramcfg.M2ERKEYR.write(0x53)
    ramcfg.M2CR.write(SRAMER)
    code = 0x2000_0100
    m.mem.write(code, bytes([0x01, 0x60, 0x00, 0xBE]))
    m.reg.r0 = address
    m.reg.r1 = 0xDEAD_BEEF
    m.reg.pc = code
    if part.startswith("STM32U5"):
        with pytest.raises(ModelError):
            await m.run(for_=us(1))
        assert m.mem.u32[address] == 0
    else:
        await m.run(for_=us(1))
        assert m.mem.u32[address] == 0xDEAD_BEEF


ECC_PARTS = (
    ("STM32U575QGIx", PREBUILT / "ramcfg_ll.elf", 0x2003_0400),
    ("STM32H573AIIx", PREBUILT / "h573" / "ramcfg_ll.elf", 0x2004_0400),
)
PATTERN = 0x1234_5678


async def ecc_entry(part: str, elf: Path, entry: str) -> popcorn.Machine:
    m = popcorn.MachineDescription(part=part, images=[popcorn.Elf(elf)]).machine()
    m.reset()
    m.reg.pc = m.sym(entry)
    stop = await m.run(budget=100_000)
    assert stop.reason is popcorn.StopReason.USER, stop
    return m


@pytest.mark.parametrize(("part", "elf", "address"), ECC_PARTS)
async def test_the_reference_manual_procedure_leaves_a_single_error_the_firmware_handler_sees(
    part: str, elf: Path, address: int
) -> None:
    m = await ecc_entry(part, elf, "single")
    assert m.var("value").value == PATTERN
    assert m.var("irqs").value == 1
    assert m.var("seen_isr").value == SEDC
    assert m.var("seen_address").value == address
    assert m.var("after_isr").value == 0
    assert m.mem.u32[address] == PATTERN


@pytest.mark.parametrize(("part", "elf", "address"), ECC_PARTS)
async def test_a_double_error_read_returns_the_raw_word_and_interrupts_with_ded(
    part: str, elf: Path, address: int
) -> None:
    m = await ecc_entry(part, elf, "dual")
    assert m.var("value").value == PATTERN ^ 3
    assert m.var("irqs").value == 1
    assert m.var("nmis").value == 0
    assert m.var("seen_isr").value == DED
    assert m.var("seen_address").value == address
    assert m.var("after_isr").value == 0


@pytest.mark.parametrize(("part", "elf", "address"), ECC_PARTS)
async def test_a_double_error_read_with_eccnmi_takes_one_nmi_and_no_interrupt(
    part: str, elf: Path, address: int
) -> None:
    m = await ecc_entry(part, elf, "nmi")
    assert m.var("value").value == PATTERN ^ 3
    assert m.var("nmis").value == 1
    assert m.var("irqs").value == 0
    assert m.var("seen_isr").value == DED
    assert m.var("seen_address").value == address
    assert m.var("after_isr").value == 0
