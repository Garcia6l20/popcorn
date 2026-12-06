"""The Cortex-M33 `core_peripherals` of every shipped U5 and H5 part."""

import functools
import json
from pathlib import Path
from typing import Any, cast

import pytest
from popcorn.stm32 import description
from popcorn.stm32.description._binder import to_mapping
from popcorn.stm32.description._core_peripherals import (
    CoreSources,
    build_core_peripherals,
    find_core_svd,
)
from popcorn.stm32.description._errors import MissingSource
from popcorn.stm32.description._shipped import compose_shipped, shipped_names
from popcorn.stm32.description._sources import default_search_paths

Json = dict[str, Any]

REFERENCE = "STM32U575ZITxQ"
H5_PART = "STM32H563ZITx"
NAMES = {"DCB", "DIB", "FPU", "ICB", "MPU", "NVIC", "SAU", "SCB", "SYST"}
BASES = {
    "SYST": 0xE000E010,
    "NVIC": 0xE000E100,
    "SCB": 0xE000ED00,
    "DCB": 0xE000EDF0,
    "MPU": 0xE000ED90,
    "SAU": 0xE000EDD0,
    "FPU": 0xE000EF34,
    "DIB": 0xE000EFB0,
    "ICB": 0xE000E000,
}
SIZED = {"DIB": 0x20050, "FPU": 0x20018, "MPU": 0x20038, "SCB": 0x2008C, "SYST": 0x20010}
NS = 0x20000


BUILT = "built"


@functools.cache
def _built() -> Json:
    try:
        svd = find_core_svd("CM33", default_search_paths().svd_dirs)
    except MissingSource as error:
        pytest.skip(f"no ST core SVD: {error}")
    patch = Path(description.__file__).parent / "core" / "CM33_patches.toml"
    listed = build_core_peripherals("CM33", CoreSources(svd=svd, patches=[patch]))
    return {"core": {"cpu": "CM33"}, "core_peripherals": to_mapping(listed)}


@functools.lru_cache(maxsize=3)
def _description(name: str) -> Json:
    if name == BUILT:
        return _built()
    return cast(Json, json.loads(compose_shipped(name)))


@pytest.fixture(params=[REFERENCE, BUILT])
def source(request: pytest.FixtureRequest) -> str:
    return cast(str, request.param)


@functools.cache
def _reference_list() -> list[Json]:
    return cast(list[Json], json.loads(compose_shipped(REFERENCE))["core_peripherals"])


def _core(name: str) -> dict[str, Json]:
    return {p["name"]: p for p in _description(name)["core_peripherals"]}


def _register(name: str, peripheral: str, register: str) -> Json:
    return next(r for r in _core(name)[peripheral]["registers"] if r["name"] == register)


def _field(register: Json, name: str) -> Json:
    return next(f for f in register["fields"] if f["name"] == name)


def _cm33_parts() -> list[str]:
    return [n for n in shipped_names() if n.startswith(("STM32U5", "STM32H5"))]


def test_the_u5_and_h5_parts_are_the_cm33_parts() -> None:
    assert len(_cm33_parts()) == 94
    for name in (REFERENCE, H5_PART):
        assert _description(name)["core"]["cpu"] == "CM33"


@pytest.mark.parametrize("name", _cm33_parts())
def test_every_cm33_part_carries_the_same_core_peripherals(name: str) -> None:
    listed = cast(Json, json.loads(compose_shipped(name)))["core_peripherals"]
    assert listed == _reference_list()


@pytest.mark.parametrize("name", ["STM32L476RETx", "STM32L151RBTx"])
def test_the_cores_other_than_the_m33_have_no_core_peripherals(name: str) -> None:
    assert _description(name)["core"]["cpu"] != "CM33"
    assert _description(name)["core_peripherals"] == []


def test_the_core_peripherals_are_the_nine_blocks_at_their_architectural_bases(source: str) -> None:
    core = _core(source)
    assert set(core) == NAMES
    assert {name: block["base"] for name, block in core.items()} == BASES
    assert all(block["irqs"] == [] and block["cross_rules"] == [] for block in core.values())
    assert all(
        block["ip"] == block["name"] and block["ip_version"] == "" for block in core.values()
    )
    assert [p["base"] for p in _description(source)["core_peripherals"]] == sorted(BASES.values())


@pytest.mark.parametrize("name", [REFERENCE, H5_PART, BUILT])
def test_the_names_bare_relies_on_keep_their_spelling_bits_and_peripheral(name: str) -> None:
    pend = _field(_register(name, "SCB", "ICSR_S"), "PENDSVSET")
    assert (pend["lsb"], pend["width"]) == (28, 1)
    pri = _field(_register(name, "SCB", "SHPR3_S"), "PRI_14")
    assert (pri["lsb"], pri["width"]) == (16, 8)
    assert (
        _register(name, "SCB", "ICSR_NS")["offset"]
        == _register(name, "SCB", "ICSR_S")["offset"] + NS
    )
    csr = _register(name, "SYST", "CSR_S")
    assert csr["aliases"] == ["SYST_CSR_S"]
    assert [(f["name"], f["lsb"], f["width"]) for f in csr["fields"]] == [
        ("COUNTFLAG", 16, 1),
        ("CLKSOURCE", 2, 1),
        ("TICKINT", 1, 1),
        ("ENABLE", 0, 1),
    ]
    assert _field(_register(name, "SYST", "RVR_S"), "RELOAD")["width"] == 24
    assert _field(_register(name, "SYST", "CVR_S"), "CURRENT")["lsb"] == 0
    demcr = _register(name, "DCB", "DEMCR")
    assert (_field(demcr, "TRCENA")["lsb"], demcr["acc"]) == (24, "read_write")
    nvic = {r["name"]: r for r in _core(name)["NVIC"]["registers"]}
    assert {f"ISER{n}" for n in range(16)} | {f"ICER{n}" for n in range(16)} <= set(nvic)
    assert {f"ISER{n}_NS" for n in range(16)} <= set(nvic)
    assert nvic["ISER0"]["offset"] == 0
    assert nvic["STIR"]["offset"] == 0xE00


def test_the_cache_block_is_dropped_and_the_float_block_is_renamed(source: str) -> None:
    assert "CM" not in _core(source)
    assert "FPE" not in _core(source)


@pytest.mark.parametrize("name", [REFERENCE, H5_PART, BUILT])
def test_a_register_has_no_bit_covered_twice(name: str) -> None:
    for peripheral in _core(name).values():
        for register in peripheral["registers"]:
            taken = 0
            for field in register["fields"]:
                bits = ((1 << field["width"]) - 1) << field["lsb"]
                assert not taken & bits, (peripheral["name"], register["name"], field["name"])
                assert field["lsb"] + field["width"] <= register["width"]
                taken |= bits


def test_registers_of_one_peripheral_overlap_only_through_alternate_of(source: str) -> None:
    for peripheral in _core(source).values():
        spans = sorted(
            (r["offset"], r["offset"] + r["width"] // 8, r["name"], r.get("alternate_of"))
            for r in peripheral["registers"]
        )
        for index, (_, end, name, link) in enumerate(spans):
            for start, _, other, other_link in spans[index + 1 :]:
                if start >= end:
                    break
                linked = link == other or other_link == name or (link and link == other_link)
                assert linked, (peripheral["name"], name, other)


def test_the_cfsr_parts_are_linked_and_the_ufsr_is_a_halfword(source: str) -> None:
    for bank in ("S", "NS"):
        assert _register(source, "SCB", f"MMFSR_{bank}")["alternate_of"] == f"CFSR_{bank}"
        assert _register(source, "SCB", f"BFSR_{bank}")["alternate_of"] == f"CFSR_{bank}"
        ufsr = _register(source, "SCB", f"UFSR_{bank}")
        assert (ufsr["width"], ufsr["alternate_of"]) == (16, f"CFSR_{bank}")


def test_every_non_secure_register_sits_at_its_secure_offset_plus_0x20000(source: str) -> None:
    checked = 0
    for peripheral in _core(source).values():
        by_name = {r["name"]: r for r in peripheral["registers"]}
        for name, register in by_name.items():
            if not name.endswith("_NS"):
                continue
            secure = by_name.get(name.removesuffix("_NS") + "_S") or by_name.get(
                name.removesuffix("_NS")
            )
            if secure is None:
                continue
            assert register["offset"] == secure["offset"] + NS, (peripheral["name"], name)
            checked += 1
    assert checked > 250


def test_the_resized_peripherals_hold_every_register(source: str) -> None:
    for name, block in _core(source).items():
        for register in block["registers"]:
            assert register["offset"] + register["width"] // 8 <= block["size"], (
                name,
                register["name"],
            )
    for name, size in SIZED.items():
        assert _core(source)[name]["size"] == size


def test_the_debug_block_has_the_non_secure_aliases_the_manuals_agree_on(source: str) -> None:
    dcb = {r["name"]: r["offset"] for r in _core(source)["DCB"]["registers"]}
    assert dcb["DHCSR_NS"] == dcb["DHCSR"] + NS
    assert dcb["DCRDR_NS"] == dcb["DCRDR"] + NS
    assert dcb["DEMCR_NS"] == dcb["DEMCR"] + NS
    assert dcb["DAUTHCTRL_NS"] == dcb["DAUTHCTRL"] + NS
    icb = {r["name"]: r["offset"] for r in _core(source)["ICB"]["registers"]}
    assert icb == {
        "ICTR": 4,
        "ACTLR": 8,
        "CPPWR": 0xC,
        "ICTR_NS": 4 + NS,
        "ACTLR_NS": 8 + NS,
        "CPPWR_NS": 0xC + NS,
    }
    assert all(r["name"] != "ICTR_NS" for r in _core(source)["NVIC"]["registers"])
    for name in ("DEMCR", "DEMCR_NS"):
        demcr = {f["name"]: f["acc"] for f in _register(source, "DCB", name)["fields"]}
        assert (demcr["SDME"], demcr["TRCENA"]) == ("read_only", "read_write")


@pytest.mark.parametrize(
    ("peripheral", "register", "reset", "mask"),
    [
        ("SYST", "CSR_S", 0, 0x10003),
        ("SAU", "CTRL", 0, 0x3),
        ("SCB", "CPUID_S", 0, 0),
        ("SCB", "CPUID_NS", 0, 0),
        ("SCB", "CCR_S", 0x201, 0xFFFFFFFF),
        ("SCB", "BFSR_S", 0, 0xFF),
        ("SCB", "UFSR_S", 0, 0xFFFF),
        ("SCB", "VTOR_S", 0, 0x7F),
        ("SCB", "VTOR_NS", 0, 0x7F),
        ("SCB", "AIRCR_S", 0xFA050000, 0xFFFF7FFF),
        ("SCB", "AIRCR_NS", 0, 0),
        ("NVIC", "ISER0", 0, 0xFFFFFFFF),
        ("NVIC", "ICER15", 0, 0xFFFFFFFF),
        ("NVIC", "ITNS15", 0, 0xFFFFFFFF),
        ("NVIC", "IPR0", 0, 0xFFFFFFFF),
        ("NVIC", "IPR119", 0, 0xFFFFFFFF),
        ("NVIC", "IPR120", 0, 0),
        ("NVIC", "ISER0_NS", 0, 0),
        ("FPU", "FPCCR_S", 0xC0000004, 0xFFFFFFFF),
        ("FPU", "FPCCR_NS", 0xC0000000, 0xFFFFFFFF),
        ("FPU", "FPCAR_S", 0, 0xFFFFFFFF),
        ("FPU", "FPDSCR_NS", 0, 0xFFFFFFFF),
        ("FPU", "MVFR0_S", 0, 0),
        ("MPU", "TYPE", 0, 0),
        ("MPU", "CTRL", 0, 0xFFFFFFFF),
        ("ICB", "ICTR", 0, 0),
        ("DCB", "DHCSR", 0, 0xFFFFFFFF),
        ("DCB", "DCRDR", 0, 0),
        ("DIB", "DPIDR0_S", 0, 0),
    ],
)
def test_the_resets_follow_the_manuals_and_unknown_ones_have_mask_zero(
    source: str, peripheral: str, register: str, reset: int, mask: int
) -> None:
    found = _register(source, peripheral, register)
    assert (found["reset"], found["reset_mask"]) == (reset, mask)
