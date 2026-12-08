"""DWARF keys of C++ variables and functions, read from the C++ name firmware built with and
without link-time optimization."""

from __future__ import annotations

from pathlib import Path

import pytest
from popcorn import Image
from popcorn.image import DebugInfo, load_debug_info
from popcorn.image.dwarf import NoDebugInfo

PREBUILT = Path(__file__).resolve().parents[3] / "tests" / "firmware" / "image" / "prebuilt"
WITH_DWARF = ["debug", "nolto", "oz"]


def elf(variant: str) -> Path:
    return PREBUILT / f"cxx-names-{variant}.elf"


def values(variant: str) -> dict[str, list[int]]:
    found: dict[str, list[int]] = {}
    for symbol in Image.elf(elf(variant)).symbols:
        found.setdefault(symbol.name, []).append(symbol.value)
    return found


@pytest.fixture(params=WITH_DWARF)
def variant(request: pytest.FixtureRequest) -> str:
    return str(request.param)


@pytest.fixture
def info(variant: str) -> DebugInfo:
    return load_debug_info(elf(variant))


def test_a_variable_is_keyed_by_its_elf_name(variant: str, info: DebugInfo) -> None:
    symbols = values(variant)
    for key in (
        "_ZN3app7sensors12sample_countE",
        "_ZN3app5motor12sample_countE",
        "_ZN3app7counter5ticksE",
        "_ZN3app3boxImE5valueE",
        "_ZN3app7sensors5gainsE",
    ):
        assert info.variables[key].address == symbols[key][0], key
    assert (
        info.variables["_ZN3app7sensors12sample_countE"].address
        != info.variables["_ZN3app5motor12sample_countE"].address
    )
    assert info.variables["c_counter"].address == symbols["c_counter"][0]
    assert info.variables["_ZN3app7counter5ticksE"].name == "ticks"


def test_a_function_is_keyed_by_its_elf_name(variant: str, info: DebugInfo) -> None:
    symbols = values(variant)
    for key in (
        "_ZN3app5scaleEm",
        "_ZN3app5scaleEmm",
        "_ZN3app5scaleEh",
        "_ZN3app6widgetC2Em",
        "_ZN3app6widgetD0Ev",
        "_ZN3app7sensors11read_sampleEm",
    ):
        assert info.functions[key].address == symbols[key][0], key
    assert info.functions["c_twice"].address == symbols["c_twice"][0]
    assert {local.name for local in info.functions["_ZN3app6widgetC2Em"].locals} >= {
        "this",
        "start",
    }
    assert [p.name for p in info.functions["_ZN3app7sensors11read_sampleEm"].params] == ["channel"]
    assert info.functions["_ZN3app5scaleEm"].name == "scale"


def test_no_c_plus_plus_entity_has_its_plain_name_as_key(info: DebugInfo) -> None:
    for plain in ("sample_count", "ticks", "scale", "bump", "poke", "read_sample", "value"):
        assert plain not in info.variables
        assert plain not in info.functions


def test_the_two_anonymous_namespace_functions_have_one_key_and_two_addresses(
    variant: str, info: DebugInfo
) -> None:
    hides = [f for f in info.functions_at.values() if f.name == "hide"]
    assert len(hides) == 2
    assert "(anonymous namespace)::hide" in info.functions
    symbols = values(variant)
    raw = [value for name, held in symbols.items() if "L4hide" in name for value in held]
    assert sorted(f.address for f in hides if f.address is not None) == sorted(raw)
    hidden = [v for v in info.variables_at.values() if v.name == "hidden"]
    assert len(hidden) == 2
    assert "(anonymous namespace)::hidden" not in info.variables


def test_every_indexed_address_is_an_elf_symbol_of_the_image(variant: str, info: DebugInfo) -> None:
    symbols = {value for held in values(variant).values() for value in held}
    assert info.variables_at
    assert info.functions_at
    for address, variable in info.variables_at.items():
        assert address == variable.address
        assert address in symbols, hex(address)
    for address, function in info.functions_at.items():
        assert address == function.address
        assert address in symbols, hex(address)


def test_address_zero_is_in_neither_index(variant: str, info: DebugInfo) -> None:
    assert 0 not in info.variables_at
    assert 0 not in info.functions_at
    if variant == "nolto":
        assert info.functions["_ZdlPv"].address == 0


def test_a_clone_with_debug_information_has_its_own_entry() -> None:
    info = load_debug_info(elf("oz"))
    clone = Image.elf(elf("oz")).lookup("_ZL7checkedmm.constprop.0").value
    function = info.functions_at[clone]
    assert function.name == "checked"
    assert function.address == clone


def test_an_image_with_no_debug_information_raises() -> None:
    with pytest.raises(NoDebugInfo):
        load_debug_info(elf("release"))


def test_a_variable_the_linker_dropped_keeps_its_key_and_is_not_indexed() -> None:
    info = load_debug_info(
        PREBUILT.parents[3] / "examples" / "stm32h573" / "pwr_flash" / "prebuilt" / "pwr_flash.elf"
    )
    assert info.variables["APBPrescTable"].address == 0
    assert 0 not in info.variables_at
    assert 0 not in info.functions_at
