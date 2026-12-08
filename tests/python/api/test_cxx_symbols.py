"""C++ names of the symbols of an image."""

from __future__ import annotations

import asyncio
import struct
from pathlib import Path

import popcorn
import pytest

ROOT = Path(__file__).parents[3]
CXX_PREBUILT = ROOT / "tests" / "firmware" / "image" / "prebuilt"
RCC_ELF = ROOT / "tests" / "firmware" / "periph" / "prebuilt" / "rcc_ll.elf"
WFI_LOOP = 0x20001000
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


def cxx_machine(m33: popcorn.PartDescription, variant: str = "debug") -> popcorn.Machine:
    m = popcorn.Machine(m33, image=popcorn.Image.elf(CXX_PREBUILT / f"cxx-names-{variant}.elf"))
    m.reset()
    return m


def test_a_symbol_is_found_by_raw_name_text_and_qualified_name(
    m33: popcorn.PartDescription,
) -> None:
    m = cxx_machine(m33)
    raw = m.sym("_ZN3app7counter4bumpEm")
    assert m.sym("app::counter::bump(unsigned long)") == raw
    assert m.sym("app::counter::bump") == raw
    assert m.sym("app::sensors::sample_count") == m.sym("_ZN3app7sensors12sample_countE")
    assert m.symbols["_ZN3app7counter4bumpEm"].demangled == "app::counter::bump(unsigned long)"
    assert "app::counter::bump" not in m.symbols
    assert m.fn_ptr("app::counter::bump") == raw | 1


@pytest.mark.parametrize("variant", ["debug", "release"])
def test_run_until_a_qualified_name_stops_there(m33: popcorn.PartDescription, variant: str) -> None:
    m = cxx_machine(m33, variant)
    stop = asyncio.run(m.run(until="app::widget::poke", budget=100_000))
    assert stop.reason is popcorn.StopReason.ADDRESS
    assert m.where().pc == m.sym("_ZN3app6widget4pokeEm")


def test_an_intercept_takes_a_qualified_name(m33: popcorn.PartDescription) -> None:
    m = cxx_machine(m33)
    seen: list[int] = []
    m.intercept("app::counter::bump", lambda call: seen.append(1) or call.proceed())
    asyncio.run(m.run(budget=100_000))
    assert seen == [1]


def test_an_ambiguous_qualified_name_lists_every_overload(m33: popcorn.PartDescription) -> None:
    m = cxx_machine(m33)
    with pytest.raises(popcorn.SymbolError) as caught:
        m.sym("app::scale")
    assert caught.value.ambiguous
    assert caught.value.close_matches == (
        "app::scale(unsigned long)",
        "app::scale(unsigned long, unsigned long)",
        "app::scale(unsigned char)",
    )
    for entry in caught.value.close_matches:
        assert m.sym(entry) > 0
    assert m.sym("app::scale(unsigned long, unsigned long)") == m.sym("_ZN3app5scaleEmm")


def test_a_name_error_is_raised_at_the_call_parked_and_running(
    m33: popcorn.PartDescription,
) -> None:
    m = cxx_machine(m33)
    before = m.time
    with pytest.raises(popcorn.SymbolError):
        asyncio.run(m.run(until="app::scale", budget=100_000))
    assert m.time == before

    with pytest.raises(popcorn.SymbolError, match="unknown symbol app::scalx") as miss:
        m.sym("app::scalx")
    assert not miss.value.ambiguous
    assert "app::scale(unsigned char)" in miss.value.close_matches

    m.mem.write(WFI_LOOP, struct.pack("<2H", 0xBF30, 0xE7FD))
    m.reg.pc = WFI_LOOP

    async def body() -> None:
        async with m.running():
            with pytest.raises(popcorn.SymbolError):
                m.sym("app::scale")
            with pytest.raises(popcorn.SymbolError):
                m.sym("app::missing")

    asyncio.run(body())


def test_the_exact_name_of_any_image_beats_a_qualified_match_in_another(
    m33: popcorn.PartDescription,
) -> None:
    c_image = popcorn.Image.elf(RCC_ELF, name="c", load=False)
    cxx = popcorn.Image.elf(CXX_PREBUILT / "cxx-names-debug.elf", name="cxx")
    c_value = c_image.lookup("SystemInit").value
    cxx_value = cxx.lookup("_Z10SystemInitm").value
    assert c_value != cxx_value
    for images in ([c_image, cxx], [cxx, c_image]):
        m = popcorn.Machine(m33, image=images)
        assert m.sym("SystemInit") == c_value
        assert m.sym("SystemInit(unsigned long)") == cxx_value
        assert m.sym("SystemInit", image="cxx") == cxx_value


def test_an_ambiguity_in_the_later_image_is_not_hidden_by_an_earlier_match(
    m33: popcorn.PartDescription,
) -> None:
    one = popcorn.Image.elf(CXX_PREBUILT / "cxx-names-one.elf", load=False)
    cxx = popcorn.Image.elf(CXX_PREBUILT / "cxx-names-debug.elf")
    alone = popcorn.Machine(m33, image=[cxx, one])
    assert alone.sym("app::scale") == one.lookup("_ZN3app5scaleEm").value
    later = popcorn.Machine(m33, image=[one, cxx])
    with pytest.raises(popcorn.SymbolError) as caught:
        later.sym("app::scale")
    assert caught.value.ambiguous


def test_the_name_of_every_symbol_finds_that_symbol_or_is_ambiguous() -> None:
    image = popcorn.Image.elf(CXX_PREBUILT / "cxx-names-debug.elf")
    for symbol in image.symbols:
        try:
            found = image.lookup(symbol.display_name)
        except popcorn.SymbolError as error:
            assert error.ambiguous
            continue
        assert found.value == symbol.value
