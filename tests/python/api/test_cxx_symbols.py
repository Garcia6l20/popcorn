"""C++ names of the symbols of an image."""

from __future__ import annotations

import asyncio
import struct
from pathlib import Path

import popcorn
import pytest
from popcorn._image_view import ImageView
from popcorn._machine_call import call_signature
from popcorn._machine_events import Call, Return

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


def test_variables_of_two_namespaces_are_two_cells(m33: popcorn.PartDescription) -> None:
    m = cxx_machine(m33)
    sensors = m.var("app::sensors::sample_count")
    motor = m.var("app::motor::sample_count")
    assert sensors.address == m.sym("_ZN3app7sensors12sample_countE")
    assert motor.address == m.sym("_ZN3app5motor12sample_countE")
    sensors.value = 1
    motor.value = 2
    assert (sensors.value, motor.value) == (1, 2)
    assert m.ref.var("app::motor::sample_count") is not None


def test_a_variable_has_one_address_under_every_form_of_its_name(
    m33: popcorn.PartDescription,
) -> None:
    m = cxx_machine(m33)
    ticks = m.sym("_ZN3app7counter5ticksE")
    for name in ("app::counter::ticks", "_ZN3app7counter5ticksE"):
        assert m.var(name).address == ticks
        assert m.image.var(name).address == ticks
    assert m.image.var("app::counter::ticks").value == 7
    assert m.var("app::box<unsigned long>::value").address == m.sym("_ZN3app3boxImE5valueE")
    assert m.var("c_counter").address == m.sym("c_counter")


def test_a_plain_name_of_a_namespaced_variable_lists_the_qualified_name(
    m33: popcorn.PartDescription,
) -> None:
    m = cxx_machine(m33)
    with pytest.raises(popcorn.SymbolError) as caught:
        m.var("sample_count")
    assert not caught.value.ambiguous
    assert "app::sensors::sample_count" in caught.value.close_matches


def test_the_anonymous_namespace_variable_of_two_units_is_ambiguous(
    m33: popcorn.PartDescription,
) -> None:
    m = cxx_machine(m33)
    with pytest.raises(popcorn.SymbolError) as caught:
        m.var("(anonymous namespace)::hidden")
    assert caught.value.ambiguous
    assert caught.value.close_matches == (
        "_ZN12_GLOBAL__N_1L6hiddenE.lto_priv.0",
        "_ZN12_GLOBAL__N_1L6hiddenE.lto_priv.1",
    )
    for entry in caught.value.close_matches:
        assert m.var(entry).address == m.sym(entry)


def test_a_symbol_that_is_no_variable_says_so(m33: popcorn.PartDescription) -> None:
    m = cxx_machine(m33)
    for name in ("_ZGVZL17with_local_staticmE7latched", "app::counter::bump"):
        with pytest.raises(popcorn.SymbolError, match="is not a module-scope variable"):
            m.var(name)
    release = cxx_machine(m33, "release")
    with pytest.raises(popcorn.SymbolError, match="has no debug information"):
        release.var("app::counter::ticks")
    assert release.sym("app::counter::ticks") == release.sym("_ZN3app7counter5ticksE")


def test_call_takes_a_qualified_name_with_its_dwarf_signature(m33: popcorn.PartDescription) -> None:
    m = cxx_machine(m33)
    assert asyncio.run(m.call("app::scale(unsigned long)", 4)).value == 8
    assert asyncio.run(m.call("app::scale(unsigned long, unsigned long)", 4, 3)).value == 12
    with pytest.raises(TypeError):
        asyncio.run(m.call("app::scale(unsigned long)", 4, 5))
    with pytest.raises(popcorn.SymbolError) as caught:
        asyncio.run(m.call("app::scale", 4))
    assert caught.value.ambiguous


def test_an_intercept_of_a_qualified_name_reads_typed_arguments(
    m33: popcorn.PartDescription,
) -> None:
    m = cxx_machine(m33)
    seen: list[tuple[int | float, ...]] = []

    def handler(call: Call) -> Return:
        seen.append(call.args_typed())
        return call.proceed()

    m.intercept("app::sensors::read_sample", handler)
    asyncio.run(m.run(budget=100_000))
    assert seen == [(1,)]


def test_a_linker_symbol_at_the_start_of_a_variable_is_no_variable() -> None:
    view = ImageView([popcorn.Image.elf(C_ELF)])
    core_clock = view.var("SystemCoreClock")
    assert core_clock.address == popcorn.Image.elf(C_ELF).lookup("_sdata").value
    for name in ("_sdata", "_edata", "_sbss"):
        with pytest.raises(popcorn.SymbolError, match="is not a module-scope variable"):
            view.var(name)


def test_the_key_of_an_image_with_debug_information_is_tried_before_the_symbol_of_another(
    m33: popcorn.PartDescription,
) -> None:
    with_dwarf = popcorn.Image.elf(CXX_PREBUILT / "cxx-names-debug.elf")
    without = popcorn.Image.elf(CXX_PREBUILT / "cxx-names-release.elf")
    m = popcorn.Machine(m33, image=[with_dwarf, without])
    assert m.var("c_counter").address == with_dwarf.lookup("c_counter").value


def test_a_call_types_the_second_of_two_statics_of_one_name_by_its_address(
    m33: popcorn.PartDescription,
) -> None:
    image = popcorn.Image.elf(CXX_PREBUILT / "image.elf")
    m = popcorn.Machine(m33, image=image)
    first, second = sorted(s.value for s in image.symbols if s.name == "scale")
    for entry in (first, second):
        signature = call_signature(m, "scale", entry)
        assert signature.params is not None
        assert [p.size for p in signature.params] == [4]
    assert call_signature(m, "scale", second + 2).params is None


def test_a_clone_takes_the_parameter_list_of_its_original(m33: popcorn.PartDescription) -> None:
    m = cxx_machine(m33, "oz")
    with pytest.raises(TypeError):
        asyncio.run(m.call("_ZL7checkedmm.constprop.0", 5))
