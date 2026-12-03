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
SRAM1_STACK = 0x2002_0000


async def ecc_entry(
    part: str, elf: Path, entry: str, reason: popcorn.StopReason = popcorn.StopReason.USER
) -> popcorn.Machine:
    m = popcorn.MachineDescription(part=part, images=[popcorn.Elf(elf)]).machine()
    m.reset()
    m.reg.sp = SRAM1_STACK
    m.reg.pc = m.sym(entry)
    stop = await m.run(budget=1_000_000)
    assert stop.reason is reason, stop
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


SRAM3_PARTS = (
    ("STM32U575ZITxQ", 0x2004_0000, 0x200B_0000),
    ("STM32U585ZITxQ", 0x2004_0000, 0x200B_0000),
    ("STM32H562RGVx", 0x2005_0000, 0x2009_0000),
    ("STM32H563IIKx", 0x2005_0000, 0x2009_0000),
    ("STM32H573IIKxQ", 0x2005_0000, 0x2009_0000),
)
CFSR = 0xE000_ED28
BFAR = 0xE000_ED38


async def store(m: popcorn.Machine, at: int, value: int) -> popcorn.StopReason:
    code = 0x2000_0100
    m.mem.write(code, bytes([0x01, 0x60, 0x00, 0xBE]))
    m.mem.u32[CFSR] = 0xFFFF_FFFF
    m.reg.r0 = at
    m.reg.r1 = value
    m.reg.pc = code
    return (await m.run(for_=us(5))).reason


@pytest.mark.parametrize(("part", "sram3", "block"), SRAM3_PARTS)
async def test_the_sram3_check_byte_block_is_ram_with_ecce_clear_and_a_bus_fault_with_ecce_set(
    part: str, sram3: int, block: int
) -> None:
    m = popcorn.MachineDescription(part=part, images=[]).machine()
    m.reset()
    m.periph.RCC.AHB1ENR.RAMCFGEN = 1
    assert block - sram3 == (0x7_0000 if part.startswith("STM32U5") else 0x4_0000)
    for at in (block, block + 0xFFFC, block - 4):
        assert await store(m, at, 0x11) is popcorn.StopReason.USER
        assert m.mem.u32[at] == 0x11
    m.periph.RAMCFG.M3CR.write(ECCE)
    for at in (block, block + 0xFFFC):
        assert await store(m, at, 0x22) is popcorn.StopReason.FAULT
        assert m.mem.u32[CFSR] == 0x8200
        assert m.mem.u32[BFAR] == at
        assert m.mem.u32[at] == 0x11
    assert await store(m, block - 4, 0x33) is popcorn.StopReason.USER
    assert m.mem.u32[block - 4] == 0x33
    assert await store(m, block + 0x1_0000, 0x44) is popcorn.StopReason.FAULT


SRAM3_ECC_PARTS = (
    ("STM32U575QGIx", PREBUILT / "ramcfg_ll.elf", 0x2004_0000, 0x200B_0000),
    ("STM32H573AIIx", PREBUILT / "h573" / "ramcfg_ll.elf", 0x2005_0000, 0x2009_0000),
)


@pytest.mark.parametrize(("part", "elf", "sram3", "block"), SRAM3_ECC_PARTS)
@pytest.mark.parametrize(("entry", "offset"), [("sram3_first", 0), ("sram3_last", 0x3_FFFC)])
async def test_the_reference_manual_procedure_on_the_first_and_last_sram3_ecc_word(
    part: str, elf: Path, sram3: int, block: int, entry: str, offset: int
) -> None:
    m = await ecc_entry(part, elf, entry)
    assert m.var("value").value == PATTERN
    assert m.var("irqs").value == 1
    assert m.var("seen_isr").value == SEDC
    assert m.var("seen_address").value == sram3 + offset
    assert m.mem.u32[sram3 + offset] == PATTERN


@pytest.mark.parametrize(("part", "elf", "sram3", "block"), SRAM3_ECC_PARTS)
async def test_firmware_reading_the_check_byte_block_after_setting_ecce_takes_a_precise_bus_fault(
    part: str, elf: Path, sram3: int, block: int
) -> None:
    m = await ecc_entry(part, elf, "storage", popcorn.StopReason.FAULT)
    assert m.var("value").value == PATTERN
    assert m.mem.u32[CFSR] == 0x8200
    assert m.mem.u32[BFAR] == block + 4


@pytest.mark.parametrize(("part", "elf", "sram3", "block"), SRAM3_ECC_PARTS)
async def test_firmware_writing_sram3_right_after_its_erase_and_ecce_stops_on_the_h5(
    part: str, elf: Path, sram3: int, block: int
) -> None:
    if part.startswith("STM32H5"):
        with pytest.raises(ModelError):
            await ecc_entry(part, elf, "erase_write")
    else:
        m = await ecc_entry(part, elf, "erase_write")
        assert m.mem.u32[sram3 + 0x80] == PATTERN
    m = await ecc_entry(part, elf, "erase_read_write")
    assert m.mem.u32[sram3 + 0x80] == PATTERN


@pytest.mark.parametrize(("part", "sram3", "block"), SRAM3_PARTS)
def test_clearing_ecce_of_sram3_writes_its_check_bytes_into_the_u5_block(
    part: str, sram3: int, block: int
) -> None:
    m = popcorn.MachineDescription(part=part, images=[]).machine()
    m.reset()
    m.periph.RCC.AHB1ENR.RAMCFGEN = 1
    ramcfg = m.periph.RAMCFG
    ramcfg.M3CR.write(ECCE)
    m.mem.u32[sram3 + 4] = 0x1234_5678
    ramcfg.M3ECCKEYR.write(0xAE)
    ramcfg.M3ECCKEYR.write(0x75)
    ramcfg.M3CR.write(0)
    assert m.mem.read(block, 2) == (bytes([0, 0x1A]) if part.startswith("STM32U5") else bytes(2))


async def load(m: popcorn.Machine, at: int) -> int:
    code = 0x2000_0100
    m.mem.write(code, bytes([0x02, 0x68, 0x00, 0xBE]))
    m.reg.r0 = at
    m.reg.pc = code
    assert (await m.run(for_=us(5))).reason is popcorn.StopReason.USER
    return m.reg.r2


@pytest.mark.parametrize(("part", "elf", "address"), PARTS)
@pytest.mark.parametrize(
    ("data_mask", "check_mask", "value", "flags"),
    [
        (1, 0, PATTERN, SEDC),
        (3, 0, PATTERN ^ 3, DED),
        (0, 1, PATTERN, SEDC),
        (0xF, 0, PATTERN ^ 0xF, 0),
    ],
)
async def test_an_injected_error_is_reported_by_the_next_firmware_read(
    part: str, elf: Path, address: int, data_mask: int, check_mask: int, value: int, flags: int
) -> None:
    m = machine(part, elf)
    ramcfg = m.periph.RAMCFG
    ramcfg.M2CR.write(ECCE | ALE)
    m.mem.u32[address] = PATTERN
    assert ramcfg.inject_ecc_error(address, data_mask, check_mask) is None
    assert ramcfg.M2ISR.read() == 0
    ramcfg.M2IER.write(SEIE | DEIE)
    assert await load(m, address) == value
    assert ramcfg.M2ISR.read() & (SEDC | DED) == flags
    latched = ramcfg.M2DEAR.read() if flags == DED else ramcfg.M2SEAR.read()
    assert latched == (address if flags else 0)


@pytest.mark.parametrize(("part", "elf", "address"), PARTS)
def test_the_injection_refuses_bad_arguments_ecce_clear_and_a_word_in_error(
    part: str, elf: Path, address: int
) -> None:
    m = machine(part, elf)
    ramcfg = m.periph.RAMCFG
    m.mem.u32[address] = PATTERN
    with pytest.raises(ModelError) as clear:
        ramcfg.inject_ecc_error(address)
    assert clear.value.register == "M2CR"
    ramcfg.M2CR.write(ECCE)
    with pytest.raises(TypeError, match="data_mask"):
        ramcfg.inject_ecc_error(address, True)
    with pytest.raises(ValueError, match="check_mask"):
        ramcfg.inject_ecc_error(address, 0, 0x80)
    with pytest.raises(ValueError, match="data_mask"):
        ramcfg.inject_ecc_error(address, 1 << 32)
    with pytest.raises(ValueError, match="aligned word"):
        ramcfg.inject_ecc_error(address + 2)
    with pytest.raises(ValueError, match="aligned word"):
        ramcfg.inject_ecc_error(0x2000_0400)
    with pytest.raises(ModelError):
        m.periph.RCC.inject_ecc_error(address)
    assert m.mem.u32[address] == PATTERN
    ramcfg.inject_ecc_error(address)
    with pytest.raises(ModelError) as again:
        ramcfg.inject_ecc_error(address, 3)
    assert again.value.register == "M2ISR"
    assert m.mem.u32[address] == PATTERN


@pytest.mark.parametrize(("part", "elf", "address"), PARTS)
async def test_the_injection_refusal_is_the_same_parked_and_from_a_posted_call_of_a_run(
    part: str, elf: Path, address: int
) -> None:
    m = machine(part, elf)
    ramcfg = m.periph.RAMCFG
    with pytest.raises(ModelError) as parked:
        ramcfg.inject_ecc_error(address)
    refused: list[str] = []

    def inject() -> None:
        try:
            ramcfg.inject_ecc_error(address)
        except ModelError as error:
            refused.append(error.register)

    m.loop.post(inject, at=m.time + us(2))
    assert (await m.run(for_=us(10))).reason is popcorn.StopReason.TIME
    assert refused == [parked.value.register]
    async with m.running():
        with pytest.raises(popcorn.MachineRunning):
            ramcfg.inject_ecc_error(address)
