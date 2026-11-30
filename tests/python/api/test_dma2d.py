"""The STM32U5 DMA2D: its registers, flags and CLUT memories through the Python register views."""

import struct
from pathlib import Path

import popcorn
import pytest
from popcorn.stm32 import mcu, support

PREBUILT = Path(__file__).parents[2] / "firmware" / "periph" / "prebuilt"
PARTS = ("STM32U575QGIx", "STM32U585AIIx")
ELF = PREBUILT / "rcc_ll.elf"
CEIF = 1 << 5
TCIF = 1 << 1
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
