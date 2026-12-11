"""The STM32U5 DMA2D: its registers, flags and CLUT memories through the Python register views."""

import struct
from pathlib import Path

import popcorn
import pytest
from popcorn.stm32 import mcu, support
from popcorn.units import us

PREBUILT = Path(__file__).parents[2] / "firmware" / "periph" / "prebuilt"
PARTS = ("STM32U575QGIx", "STM32U585AIIx")
ELF = PREBUILT / "rcc_ll.elf"
CEIF = 1 << 5
TCIF = 1 << 1
CTCIF = 1 << 4
TWIF = 1 << 2
FGCLUT = 0x400
IRQ = 118
NVIC_ISPR0 = 0xE000_E200
BGCLUT = 0x800


def machine(part: str) -> popcorn.Machine:
    m = popcorn.MachineDescription(part=part, images=[popcorn.Elf(ELF)]).machine()
    m.reset()
    m.reg.pc = m.sym("idle")
    m.periph.RCC.AHB1ENR.DMA2DEN = 1
    return m


@pytest.mark.parametrize("part", PARTS)
def test_the_dma2d_has_a_builtin_model(part: str) -> None:
    assert {p.name: p.model for p in support(mcu(part))}["DMA2D"] == "builtin"


@pytest.mark.parametrize("part", PARTS)
def test_a_start_with_no_lines_sets_the_configuration_error_flag(part: str) -> None:
    m = machine(part)
    dma2d = m.periph.DMA2D
    assert dma2d.ISR.read() == 0
    dma2d.CR.write(3 << 16)
    dma2d.NLR.write(16 << 16)
    dma2d.CR.write((3 << 16) | 1)
    assert dma2d.ISR.read() == CEIF
    assert dma2d.CR.read() == 3 << 16
    dma2d.IFCR.write(CEIF)
    assert dma2d.ISR.read() == 0
    assert dma2d.IFCR.read() == 0


@pytest.mark.parametrize("part", PARTS)
def test_ifcr_clears_a_flag_through_the_register_views(part: str) -> None:
    m = machine(part)
    dma2d = m.periph.DMA2D
    assert dma2d.ISR.read() == 0
    dma2d.ISR.poke(CEIF=1, TCIF=1)
    assert dma2d.ISR.read() == CEIF | TCIF
    dma2d.IFCR.write(CEIF)
    assert dma2d.ISR.read() == TCIF
    assert dma2d.IFCR.read() == 0
    dma2d.IFCR.write(0)
    assert dma2d.ISR.read() == TCIF


@pytest.mark.parametrize("part", PARTS)
def test_the_clut_words_are_stored_per_bank(part: str) -> None:
    m = machine(part)
    dma2d = m.periph.DMA2D
    base = next(p.base for p in mcu(part).peripherals if p.name == "DMA2D")
    for index in (0, 1, 255):
        m.mem.write(base + FGCLUT + 4 * index, struct.pack("<I", 0xA0000000 + index))
        m.mem.write(base + BGCLUT + 4 * index, struct.pack("<I", 0xB0000000 + index))
    for index in (0, 1, 255):
        fg = struct.unpack("<I", m.mem.read(base + FGCLUT + 4 * index, 4))[0]
        bg = struct.unpack("<I", m.mem.read(base + BGCLUT + 4 * index, 4))[0]
        assert (fg, bg) == (0xA0000000 + index, 0xB0000000 + index)
    assert dma2d.FGCLUT.read() == 0xA0000000
    assert dma2d.BGCLUT.read() == 0xB0000000


def irq_pending(m: popcorn.Machine) -> bool:
    word = struct.unpack("<I", m.mem.read(NVIC_ISPR0 + 4 * (IRQ // 32), 4))[0]
    return bool(word >> (IRQ % 32) & 1)


@pytest.mark.parametrize("part", PARTS)
def test_a_poke_moves_the_irq_line_and_reaches_the_clut_word(part: str) -> None:
    m = machine(part)
    dma2d = m.periph.DMA2D
    base = next(p.base for p in mcu(part).peripherals if p.name == "DMA2D")
    assert not irq_pending(m)
    dma2d.CR.poke(TCIE=1)
    assert not irq_pending(m)
    dma2d.ISR.poke(TCIF=1)
    assert irq_pending(m)
    dma2d.FGCLUT.poke(0x12345678)
    assert struct.unpack("<I", m.mem.read(base + FGCLUT, 4))[0] == 0x12345678


@pytest.mark.parametrize("part", PARTS)
async def test_a_register_to_memory_fill_writes_each_line_and_keeps_the_bytes_between(
    part: str,
) -> None:
    m = machine(part)
    dma2d = m.periph.DMA2D
    output = 0x2000_0000
    m.mem.write(output, bytes([0xA5] * 16))
    dma2d.OPFCCR.write((1 << 21) | 2)
    dma2d.OCOLR_RGB565.write(0xF800)
    dma2d.OMAR.write(output)
    dma2d.OOR.write(2)
    dma2d.NLR.write((2 << 16) | 2)
    dma2d.LWR.write(2)
    dma2d.CR.write(3 << 16)
    dma2d.CR.write((3 << 16) | 1)
    assert m.mem.read(output, 16) == bytes([0xA5] * 16)
    await m.run(for_=us(20))
    assert dma2d.ISR.read() == TCIF | TWIF
    pixels = struct.pack("<2H", 0xF800, 0xF800)
    assert m.mem.read(output, 16) == pixels + bytes([0xA5] * 4) + pixels + bytes([0xA5] * 4)


@pytest.mark.parametrize("part", PARTS)
async def test_a_blend_of_an_argb8888_foreground_over_an_rgb565_background_lands_in_memory(
    part: str,
) -> None:
    m = machine(part)
    dma2d = m.periph.DMA2D
    foreground, background, output = 0x2000_0000, 0x2000_0100, 0x2000_0200
    m.mem.write(foreground, bytes([0x00, 0x00, 0xFF, 0x80, 0x00, 0xFF, 0x00, 0xFF]))
    m.mem.write(background, struct.pack("<2H", 0x001F, 0xF800))
    m.mem.write(output, bytes([0xA5] * 8))
    dma2d.FGPFCCR.write(0)
    dma2d.FGMAR.write(foreground)
    dma2d.BGPFCCR.write(2)
    dma2d.BGMAR.write(background)
    dma2d.OPFCCR.write(2)
    dma2d.OMAR.write(output)
    dma2d.NLR.write((2 << 16) | 1)
    dma2d.LWR.write(1)
    dma2d.CR.write(2 << 16)
    dma2d.CR.write((2 << 16) | 1)
    assert dma2d.ISR.read() == 0
    assert m.mem.read(output, 8) == bytes([0xA5] * 8)
    await m.run(for_=us(20))
    assert dma2d.ISR.read() == TCIF | TWIF
    assert dma2d.CR.read() == 2 << 16
    assert m.mem.read(output, 8) == bytes([0x0F, 0x80, 0xE0, 0x07]) + bytes([0xA5] * 4)


@pytest.mark.parametrize("part", PARTS)
async def test_an_l8_image_converts_through_a_clut_the_dma2d_loaded(part: str) -> None:
    m = machine(part)
    dma2d = m.periph.DMA2D
    base = next(p.base for p in mcu(part).peripherals if p.name == "DMA2D")
    table, source, output = 0x2000_0000, 0x2000_0100, 0x2000_0200
    entries = (0xFF102030, 0x80405060, 0x00708090, 0x7FA0B0C0)
    m.mem.write(table, struct.pack("<4I", *entries))
    m.mem.write(source, bytes([2, 0, 3, 1]))
    m.mem.write(output, bytes([0xA5] * 16))
    dma2d.FGCMAR.write(table)
    dma2d.FGPFCCR.write((3 << 8) | (1 << 5))
    await m.run(for_=us(20))
    assert dma2d.ISR.read() == CTCIF
    assert dma2d.FGPFCCR.read() == 3 << 8
    assert m.mem.read(base + FGCLUT, 16) == struct.pack("<4I", *entries)
    dma2d.IFCR.write(0x3F)
    dma2d.FGPFCCR.write(5)
    dma2d.FGMAR.write(source)
    dma2d.OPFCCR.write(0)
    dma2d.OMAR.write(output)
    dma2d.NLR.write((4 << 16) | 1)
    dma2d.CR.write(1 << 16)
    dma2d.CR.write((1 << 16) | 1)
    await m.run(for_=us(20))
    assert dma2d.ISR.read() == TCIF
    assert m.mem.read(output, 16) == struct.pack(
        "<4I", entries[2], entries[0], entries[3], entries[1]
    )


@pytest.mark.parametrize("part", PARTS)
async def test_a_register_to_memory_transfer_writes_by_bursts_and_ends_at_19_75_us(
    part: str,
) -> None:
    m = machine(part)
    dma2d = m.periph.DMA2D
    output = 0x2000_0000
    m.mem.write(output, bytes([0xA5] * 128))
    dma2d.OPFCCR.write(0)
    base = next(p.base for p in mcu(part).peripherals if p.name == "DMA2D")
    m.mem.write(base + 0x38, struct.pack("<I", 0x80FF4020))
    dma2d.OMAR.write(output)
    dma2d.NLR.write((16 << 16) | 2)
    dma2d.LWR.write(1)
    dma2d.CR.write(3 << 16)
    dma2d.CR.write((3 << 16) | 1)
    pixels = struct.pack("<I", 0x80FF4020) * 16
    await m.run(for_=us(3))
    assert m.mem.read(output, 128) == bytes([0xA5] * 128)
    await m.run(for_=us(1))
    assert m.mem.read(output, 128) == pixels + bytes([0xA5] * 64)
    await m.run(for_=us(11))
    assert dma2d.ISR.read() == TWIF
    assert m.mem.read(output, 128) == pixels * 2
    await m.run(for_=us(4.5))
    assert dma2d.ISR.read() == TWIF
    await m.run(for_=us(0.5))
    assert dma2d.ISR.read() == TCIF | TWIF
    assert dma2d.CR.read() == 3 << 16
