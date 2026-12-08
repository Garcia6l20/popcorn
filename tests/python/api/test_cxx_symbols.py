"""C++ names of the symbols of an image."""

from __future__ import annotations

from pathlib import Path

import popcorn

ROOT = Path(__file__).parents[3]
CXX_PREBUILT = ROOT / "tests" / "firmware" / "image" / "prebuilt"
C_ELF = ROOT / "examples" / "stm32u575" / "usb_audio" / "prebuilt" / "usb_audio.elf"


def test_a_mangled_symbol_carries_its_demangled_name() -> None:
    image = popcorn.Image.elf(CXX_PREBUILT / "cxx-names-debug.elf")
    bump = image.lookup("_ZN3app7counter4bumpEm")
    assert bump.name == "_ZN3app7counter4bumpEm"
    assert bump.demangled == "app::counter::bump(unsigned long)"
    assert bump.display_name == "app::counter::bump(unsigned long)"
    assert next(s for s in image.symbols if s.name == bump.name) == bump


def test_a_c_image_has_no_demangled_names() -> None:
    image = popcorn.Image.elf(C_ELF)
    assert image.symbols
    for symbol in image.symbols:
        assert symbol.demangled == ""
        assert symbol.display_name == symbol.name
