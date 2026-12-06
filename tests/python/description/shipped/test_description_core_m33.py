"""The Cortex-M33 `core_peripherals` of every shipped U5 and H5 part: system control and trace."""

import functools
import json
import tomllib
import xml.etree.ElementTree as ET
from pathlib import Path
from typing import Any, cast

import pytest
from popcorn.stm32 import description
from popcorn.stm32.description._binder import to_mapping
from popcorn.stm32.description._core_peripherals import (
    CoreSources,
    build_core_peripherals,
    find_core_svd,
    registers_without_mask,
)
from popcorn.stm32.description._errors import MissingSource
from popcorn.stm32.description._shipped import compose_shipped, shipped_names
from popcorn.stm32.description._sources import default_search_paths

Json = dict[str, Any]

REFERENCE = "STM32U575ZITxQ"
H5_PART = "STM32H563ZITx"
NAMES = {"DCB", "DIB", "DWT", "FPU", "ICB", "ITM", "MPU", "NVIC", "SAU", "SCB", "SYST", "TPIU"}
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
    "ITM": 0xE0000000,
    "DWT": 0xE0001000,
    "TPIU": 0xE0040000,
}
SIZED = {"DIB": 0x20050, "FPU": 0x20018, "MPU": 0x20038, "SCB": 0x2008C, "SYST": 0x20010}
NS = 0x20000


BUILT = "built"
CORE_DIR = Path(description.__file__).parent / "core"
PATCH = CORE_DIR / "CM33_patches.toml"
TRACE_SVD = CORE_DIR / "Cortex-M-trace-CM33.svd"


@functools.cache
def _built() -> Json:
    try:
        svd = find_core_svd("CM33", default_search_paths().svd_dirs)
    except MissingSource as error:
        pytest.skip(f"no ST core SVD: {error}")
    listed = build_core_peripherals("CM33", CoreSources(svd=svd, trace=TRACE_SVD, patches=[PATCH]))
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


@pytest.mark.parametrize("name", ["STM32L151RBTx", "STM32L476RGTx"])
def test_the_cores_other_than_the_m33_have_another_core_list(name: str) -> None:
    assert _description(name)["core"]["cpu"] != "CM33"
    assert _description(name)["core_peripherals"] != _reference_list()
    assert _description(name)["core_peripherals"]


def test_the_core_peripherals_are_the_twelve_blocks_at_their_architectural_bases(
    source: str,
) -> None:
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
        ("SCB", "CPUID_S", 0x410FD210, 0xFF0FFFF0),
        ("SCB", "CPUID_NS", 0x410FD210, 0xFF0FFFF0),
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


ID_RESETS = {
    "ID_PFR0": (0x30, 0x0FFFFFFF),
    "ID_PFR1": (0x200, 0xFFFFFF0F),
    "ID_DFR0": (0x0, 0xFF0FFFFF),
    "ID_AFR0": (0x0, 0x0),
    "ID_MMFR0": (0x00101F40, 0xFFFFFFFF),
    "ID_MMFR1": (0x0, 0xFFFFFFFF),
    "ID_MMFR2": (0x01000000, 0xFFFFFFFF),
    "ID_MMFR3": (0x0, 0xFFFFFFFF),
    "ID_ISAR0": (0x01101110, 0xFFF0FFFF),
    "ID_ISAR1": (0x02210000, 0xFFFF0FFF),
    "ID_ISAR2": (0x20232232, 0xFFFFFFFF),
    "ID_ISAR3": (0x01111131, 0xFFFFFFFF),
    "ID_ISAR4": (0x01310132, 0xFFFFFFFF),
    "ID_ISAR5": (0x0, 0xFFFFFFFF),
}


@pytest.mark.parametrize("bank", ["S", "NS"])
@pytest.mark.parametrize("name", sorted(ID_RESETS))
def test_the_identification_registers_reset_to_the_trm_values_in_both_banks(
    source: str, name: str, bank: str
) -> None:
    found = _register(source, "SCB", f"{name}_{bank}")
    assert (found["reset"], found["reset_mask"]) == ID_RESETS[name]
    assert found["acc"] == "read_only"


def test_every_revision_dependent_reset_is_marked_inferred_with_the_trm_revision() -> None:
    rules = tomllib.loads((CORE_DIR / "CM33_patches.toml").read_text())["resets"]
    named = [
        rule
        for rule in rules
        if rule["peripheral"] == "SCB"
        and any(r.startswith(("CPUID", "ID_")) for r in rule.get("registers") or [rule["register"]])
    ]
    assert len(named) == 14
    for rule in named:
        if "CPUID_S" in (rule.get("registers") or []):
            assert not rule["source"].startswith("inferred"), rule["source"]
            assert "RM0456 and RM0481" in rule["source"], rule["source"]
        else:
            assert rule["source"].startswith("inferred, M33 TRM r1p0"), rule["source"]


READ_CLEAR = {
    *{("SYST", f"CSR_{bank}", "COUNTFLAG") for bank in ("S", "NS")},
    *{
        ("DCB", register, flag)
        for register in ("DHCSR", "DHCSR_NS")
        for flag in ("S_RESTART_ST", "S_RESET_ST", "S_RETIRE_ST")
    },
    *{("DWT", f"FUNCTION{n}", "MATCHED") for n in range(4)},
}
DHCSR_STATUS = {
    "S_RESTART_ST",
    "S_RESET_ST",
    "S_RETIRE_ST",
    "S_FPD",
    "S_SUIDE",
    "S_NSUIDE",
    "S_SDE",
    "S_LOCKUP",
    "S_SLEEP",
    "S_HALT",
    "S_REGRDY",
}


def test_only_the_sticky_flags_a_read_clears_carry_a_read_action(source: str) -> None:
    for peripheral, block in _core(source).items():
        for register in block["registers"]:
            for field in register["fields"]:
                key = (peripheral, register["name"], field["name"])
                assert (field["on_read"] == "clear") == (key in READ_CLEAR), key


@pytest.mark.parametrize("register", ["DHCSR", "DHCSR_NS"])
def test_the_debug_status_bits_are_read_only_and_the_control_bits_are_not(
    source: str, register: str
) -> None:
    for field in _register(source, "DCB", register)["fields"]:
        expected = "read_only" if field["name"] in DHCSR_STATUS else "read_write"
        assert field["acc"] == expected, field["name"]


@pytest.mark.parametrize("register", ["CSR_S", "CSR_NS"])
def test_the_systick_count_flag_is_read_only(source: str, register: str) -> None:
    assert _field(_register(source, "SYST", register), "COUNTFLAG")["acc"] == "read_only"
    assert _field(_register(source, "SYST", register), "ENABLE")["acc"] == "read_write"


def test_a_field_name_is_used_once_in_a_register(source: str) -> None:
    for peripheral, block in _core(source).items():
        for register in block["registers"]:
            names = [f["name"] for f in register["fields"]]
            assert len(names) == len(set(names)), (peripheral, register["name"])


TRACE_STIMULUS = [("ITM", f"STIM{n}", 4 * n, "read_write", 0x0, 0x0) for n in range(32)]

TRACE_REGISTERS = [
    *TRACE_STIMULUS,
    ("ITM", "TER", 0xE00, "read_write", 0x0, 0xFFFFFFFF),
    ("ITM", "TPR", 0xE40, "read_write", 0x0, 0xFFFFFFFF),
    ("ITM", "TCR", 0xE80, "read_write", 0x0, 0xFFFFFFFF),
    ("ITM", "INT_ATREADY", 0xEF0, "read_only", 0x0, 0xFFFFFFFF),
    ("ITM", "INT_ATVALID", 0xEF8, "write_only", 0x0, 0xFFFFFFFF),
    ("ITM", "ITCTRL", 0xF00, "read_write", 0x0, 0xFFFFFFFF),
    ("ITM", "LAR", 0xFB0, "write_only", 0x0, 0x0),
    ("ITM", "LSR", 0xFB4, "read_only", 0x0, 0x0),
    ("ITM", "DEVARCH", 0xFBC, "read_only", 0x47701A01, 0xFFFFFFFF),
    ("ITM", "DEVTYPE", 0xFCC, "read_only", 0x43, 0xFFFFFFFF),
    ("ITM", "PIDR4", 0xFD0, "read_only", 0x4, 0xFFFFFFFF),
    ("ITM", "PIDR5", 0xFD4, "read_only", 0x0, 0xFFFFFFFF),
    ("ITM", "PIDR6", 0xFD8, "read_only", 0x0, 0xFFFFFFFF),
    ("ITM", "PIDR7", 0xFDC, "read_only", 0x0, 0xFFFFFFFF),
    ("ITM", "PIDR0", 0xFE0, "read_only", 0x21, 0xFFFFFFFF),
    ("ITM", "PIDR1", 0xFE4, "read_only", 0xBD, 0xFFFFFFFF),
    ("ITM", "PIDR2", 0xFE8, "read_only", 0xB, 0xFFFFFFFF),
    ("ITM", "PIDR3", 0xFEC, "read_only", 0x0, 0xFFFFFFFF),
    ("ITM", "CIDR0", 0xFF0, "read_only", 0xD, 0xFFFFFFFF),
    ("ITM", "CIDR1", 0xFF4, "read_only", 0x90, 0xFFFFFFFF),
    ("ITM", "CIDR2", 0xFF8, "read_only", 0x5, 0xFFFFFFFF),
    ("ITM", "CIDR3", 0xFFC, "read_only", 0xB1, 0xFFFFFFFF),
    ("DWT", "CTRL", 0x0, "read_write", 0x40000000, 0xFFFFFFFF),
    ("DWT", "CYCCNT", 0x4, "read_write", 0x0, 0xFFFFFFFF),
    ("DWT", "CPICNT", 0x8, "read_write", 0x0, 0x0),
    ("DWT", "EXCCNT", 0xC, "read_write", 0x0, 0x0),
    ("DWT", "SLEEPCNT", 0x10, "read_write", 0x0, 0x0),
    ("DWT", "LSUCNT", 0x14, "read_write", 0x0, 0x0),
    ("DWT", "FOLDCNT", 0x18, "read_write", 0x0, 0x0),
    ("DWT", "PCSR", 0x1C, "read_only", 0x0, 0x0),
    ("DWT", "COMP0", 0x20, "read_write", 0x0, 0x0),
    ("DWT", "FUNCTION0", 0x28, "read_write", 0x58000000, 0xFFFFFFFF),
    ("DWT", "COMP1", 0x30, "read_write", 0x0, 0x0),
    ("DWT", "FUNCTION1", 0x38, "read_write", 0xD0000000, 0xFFFFFFFF),
    ("DWT", "COMP2", 0x40, "read_write", 0x0, 0x0),
    ("DWT", "FUNCTION2", 0x48, "read_write", 0x50000000, 0xFFFFFFFF),
    ("DWT", "COMP3", 0x50, "read_write", 0x0, 0x0),
    ("DWT", "FUNCTION3", 0x58, "read_write", 0xF0000000, 0xFFFFFFFF),
    ("DWT", "DEVARCH", 0xFBC, "read_only", 0x47701A02, 0xFFFFFFFF),
    ("DWT", "DEVTYPE", 0xFCC, "read_only", 0x0, 0xFFFFFFFF),
    ("DWT", "PIDR4", 0xFD0, "read_only", 0x4, 0xFFFFFFFF),
    ("DWT", "PIDR5", 0xFD4, "read_only", 0x0, 0xFFFFFFFF),
    ("DWT", "PIDR6", 0xFD8, "read_only", 0x0, 0xFFFFFFFF),
    ("DWT", "PIDR7", 0xFDC, "read_only", 0x0, 0xFFFFFFFF),
    ("DWT", "PIDR0", 0xFE0, "read_only", 0x21, 0xFFFFFFFF),
    ("DWT", "PIDR1", 0xFE4, "read_only", 0xBD, 0xFFFFFFFF),
    ("DWT", "PIDR2", 0xFE8, "read_only", 0xB, 0xFFFFFFFF),
    ("DWT", "PIDR3", 0xFEC, "read_only", 0x0, 0xFFFFFFFF),
    ("DWT", "CIDR0", 0xFF0, "read_only", 0xD, 0xFFFFFFFF),
    ("DWT", "CIDR1", 0xFF4, "read_only", 0x90, 0xFFFFFFFF),
    ("DWT", "CIDR2", 0xFF8, "read_only", 0x5, 0xFFFFFFFF),
    ("DWT", "CIDR3", 0xFFC, "read_only", 0xB1, 0xFFFFFFFF),
    ("TPIU", "SSPSR", 0x0, "read_only", 0xF, 0xFFFFFFFF),
    ("TPIU", "CSPSR", 0x4, "read_write", 0x1, 0xFFFFFFFF),
    ("TPIU", "ACPR", 0x10, "read_write", 0x0, 0xFFFFFFFF),
    ("TPIU", "SPPR", 0xF0, "read_write", 0x1, 0xFFFFFFFF),
    ("TPIU", "FFSR", 0x300, "read_only", 0x8, 0xFFFFFFFF),
    ("TPIU", "FFCR", 0x304, "read_write", 0x102, 0xFFFFFFFF),
    ("TPIU", "PSCR", 0x308, "read_write", 0x0, 0xFFFFFFFF),
    ("TPIU", "TRIGGER", 0xEE8, "read_only", 0x0, 0xFFFFFFFF),
    ("TPIU", "ITFTTD0", 0xEEC, "read_only", 0x0, 0xFFFFFF),
    ("TPIU", "ITATBCTR2", 0xEF0, "read_write", 0x0, 0xFFFFFFFF),
    ("TPIU", "ITATBCTR0", 0xEF8, "read_only", 0x0, 0xFFFFFFFF),
    ("TPIU", "ITFTTD1", 0xEFC, "read_only", 0x0, 0xFFFFFF),
    ("TPIU", "ITCTRL", 0xF00, "read_write", 0x0, 0xFFFFFFFF),
    ("TPIU", "CLAIMSET", 0xFA0, "read_write", 0xF, 0xFFFFFFFF),
    ("TPIU", "CLAIMCLR", 0xFA4, "read_write", 0x0, 0xFFFFFFFF),
    ("TPIU", "LAR", 0xFB0, "write_only", 0x0, 0x0),
    ("TPIU", "LSR", 0xFB4, "read_only", 0x0, 0x0),
    ("TPIU", "DEVID", 0xFC8, "read_only", 0xCA1, 0xFFFFFFFF),
    ("TPIU", "DEVTYPE", 0xFCC, "read_only", 0x11, 0xFFFFFFFF),
    ("TPIU", "PIDR4", 0xFD0, "read_only", 0x4, 0xFFFFFFFF),
    ("TPIU", "PIDR5", 0xFD4, "read_only", 0x0, 0xFFFFFFFF),
    ("TPIU", "PIDR6", 0xFD8, "read_only", 0x0, 0xFFFFFFFF),
    ("TPIU", "PIDR7", 0xFDC, "read_only", 0x0, 0xFFFFFFFF),
    ("TPIU", "PIDR0", 0xFE0, "read_only", 0x21, 0xFFFFFFFF),
    ("TPIU", "PIDR1", 0xFE4, "read_only", 0xBD, 0xFFFFFFFF),
    ("TPIU", "PIDR2", 0xFE8, "read_only", 0xB, 0xFFFFFFFF),
    ("TPIU", "PIDR3", 0xFEC, "read_only", 0x0, 0xFFFFFFFF),
    ("TPIU", "CIDR0", 0xFF0, "read_only", 0xD, 0xFFFFFFFF),
    ("TPIU", "CIDR1", 0xFF4, "read_only", 0x90, 0xFFFFFFFF),
    ("TPIU", "CIDR2", 0xFF8, "read_only", 0x5, 0xFFFFFFFF),
    ("TPIU", "CIDR3", 0xFFC, "read_only", 0xB1, 0xFFFFFFFF),
]

TRACE_FIELDS = [
    ("ITM", "TER", "STIMENA", 0, 32, "read_write"),
    ("ITM", "TPR", "PRIVMASK", 0, 4, "read_write"),
    ("ITM", "TCR", "ITMENA", 0, 1, "read_write"),
    ("ITM", "TCR", "TSENA", 1, 1, "read_write"),
    ("ITM", "TCR", "SYNCENA", 2, 1, "read_write"),
    ("ITM", "TCR", "TXENA", 3, 1, "read_write"),
    ("ITM", "TCR", "SWOENA", 4, 1, "read_write"),
    ("ITM", "TCR", "STALLENA", 5, 1, "read_write"),
    ("ITM", "TCR", "TSPRESCALE", 8, 2, "read_write"),
    ("ITM", "TCR", "GTSFREQ", 10, 2, "read_write"),
    ("ITM", "TCR", "TRACEBUSID", 16, 7, "read_write"),
    ("ITM", "TCR", "BUSY", 23, 1, "read_only"),
    ("ITM", "INT_ATREADY", "ATREADY", 0, 1, "read_only"),
    ("ITM", "INT_ATREADY", "AFVALID", 1, 1, "read_only"),
    ("ITM", "INT_ATVALID", "ATVALID", 0, 1, "write_only"),
    ("ITM", "INT_ATVALID", "AFREADY", 1, 1, "write_only"),
    ("ITM", "ITCTRL", "IME", 0, 1, "read_write"),
    ("ITM", "LAR", "KEY", 0, 32, "write_only"),
    ("ITM", "LSR", "SLI", 0, 1, "read_only"),
    ("ITM", "LSR", "SLK", 1, 1, "read_only"),
    ("ITM", "LSR", "NTT", 2, 1, "read_only"),
    ("DWT", "CTRL", "CYCCNTENA", 0, 1, "read_write"),
    ("DWT", "CTRL", "POSTPRESET", 1, 4, "read_write"),
    ("DWT", "CTRL", "POSTINIT", 5, 4, "read_write"),
    ("DWT", "CTRL", "CYCTAP", 9, 1, "read_write"),
    ("DWT", "CTRL", "SYNCTAP", 10, 2, "read_write"),
    ("DWT", "CTRL", "PCSAMPLENA", 12, 1, "read_write"),
    ("DWT", "CTRL", "EXCTRCENA", 16, 1, "read_write"),
    ("DWT", "CTRL", "CPIEVTENA", 17, 1, "read_write"),
    ("DWT", "CTRL", "EXCEVTENA", 18, 1, "read_write"),
    ("DWT", "CTRL", "SLEEPEVTENA", 19, 1, "read_write"),
    ("DWT", "CTRL", "LSUEVTENA", 20, 1, "read_write"),
    ("DWT", "CTRL", "FOLDEVTENA", 21, 1, "read_write"),
    ("DWT", "CTRL", "CYCEVTENA", 22, 1, "read_write"),
    ("DWT", "CTRL", "CYCDISS", 23, 1, "read_write"),
    ("DWT", "CTRL", "NOPRFCNT", 24, 1, "read_only"),
    ("DWT", "CTRL", "NOCYCCNT", 25, 1, "read_only"),
    ("DWT", "CTRL", "NOEXTTRIG", 26, 1, "read_only"),
    ("DWT", "CTRL", "NOTRCPKT", 27, 1, "read_only"),
    ("DWT", "CTRL", "NUMCOMP", 28, 4, "read_only"),
    ("DWT", "CYCCNT", "CYCCNT", 0, 32, "read_write"),
    ("DWT", "CPICNT", "CPICNT", 0, 8, "read_write"),
    ("DWT", "EXCCNT", "EXCCNT", 0, 8, "read_write"),
    ("DWT", "SLEEPCNT", "SLEEPCNT", 0, 8, "read_write"),
    ("DWT", "LSUCNT", "LSUCNT", 0, 8, "read_write"),
    ("DWT", "FOLDCNT", "FOLDCNT", 0, 8, "read_write"),
    ("DWT", "PCSR", "EIASAMPLE", 0, 32, "read_only"),
    ("DWT", "FUNCTION0", "MATCH", 0, 4, "read_write"),
    ("DWT", "FUNCTION0", "ACTION", 4, 2, "read_write"),
    ("DWT", "FUNCTION0", "DATAVSIZE", 10, 2, "read_write"),
    ("DWT", "FUNCTION0", "MATCHED", 24, 1, "read_only"),
    ("DWT", "FUNCTION0", "ID", 27, 5, "read_only"),
    ("DWT", "FUNCTION1", "MATCH", 0, 4, "read_write"),
    ("DWT", "FUNCTION1", "ACTION", 4, 2, "read_write"),
    ("DWT", "FUNCTION1", "DATAVSIZE", 10, 2, "read_write"),
    ("DWT", "FUNCTION1", "MATCHED", 24, 1, "read_only"),
    ("DWT", "FUNCTION1", "ID", 27, 5, "read_only"),
    ("DWT", "FUNCTION2", "MATCH", 0, 4, "read_write"),
    ("DWT", "FUNCTION2", "ACTION", 4, 2, "read_write"),
    ("DWT", "FUNCTION2", "DATAVSIZE", 10, 2, "read_write"),
    ("DWT", "FUNCTION2", "MATCHED", 24, 1, "read_only"),
    ("DWT", "FUNCTION2", "ID", 27, 5, "read_only"),
    ("DWT", "FUNCTION3", "MATCH", 0, 4, "read_write"),
    ("DWT", "FUNCTION3", "ACTION", 4, 2, "read_write"),
    ("DWT", "FUNCTION3", "DATAVSIZE", 10, 2, "read_write"),
    ("DWT", "FUNCTION3", "MATCHED", 24, 1, "read_only"),
    ("DWT", "FUNCTION3", "ID", 27, 5, "read_only"),
    ("TPIU", "SSPSR", "PORTSIZE", 0, 32, "read_only"),
    ("TPIU", "CSPSR", "CWIDTH", 0, 32, "read_write"),
    ("TPIU", "ACPR", "PRESCALER", 0, 13, "read_write"),
    ("TPIU", "SPPR", "TXMODE", 0, 2, "read_write"),
    ("TPIU", "FFSR", "FLINPROG", 0, 1, "read_only"),
    ("TPIU", "FFSR", "FTSTOPPED", 1, 1, "read_only"),
    ("TPIU", "FFSR", "TCPRESENT", 2, 1, "read_only"),
    ("TPIU", "FFSR", "FTNONSTOP", 3, 1, "read_only"),
    ("TPIU", "FFCR", "ENFCONT", 1, 1, "read_write"),
    ("TPIU", "FFCR", "FONMAN", 6, 1, "read_write"),
    ("TPIU", "FFCR", "TRIGIN", 8, 1, "read_only"),
    ("TPIU", "PSCR", "PSCOUNT", 0, 5, "read_write"),
    ("TPIU", "TRIGGER", "TRIGGER", 0, 1, "read_only"),
    ("TPIU", "ITATBCTR2", "ATREADY", 0, 1, "read_write"),
    ("TPIU", "ITATBCTR2", "AFVALID", 1, 1, "read_write"),
    ("TPIU", "ITATBCTR0", "ATVALID", 0, 1, "read_only"),
    ("TPIU", "ITATBCTR0", "AFREADY", 1, 1, "read_only"),
    ("TPIU", "ITCTRL", "MODE", 0, 2, "read_write"),
    ("TPIU", "LAR", "KEY", 0, 32, "write_only"),
    ("TPIU", "LSR", "SLI", 0, 1, "read_only"),
    ("TPIU", "LSR", "SLK", 1, 1, "read_only"),
    ("TPIU", "LSR", "NTT", 2, 1, "read_only"),
    ("TPIU", "DEVID", "NRZVALID", 11, 1, "read_only"),
    ("TPIU", "DEVID", "MANCVALID", 10, 1, "read_only"),
    ("TPIU", "DEVID", "PTINVALID", 9, 1, "read_only"),
    ("TPIU", "DEVID", "FIFOSZ", 6, 3, "read_only"),
    ("TPIU", "DEVID", "CLKRELAT", 5, 1, "read_only"),
    ("TPIU", "DEVID", "MAXNUM", 0, 5, "read_only"),
    ("TPIU", "DEVTYPE", "MAJOR", 0, 4, "read_only"),
    ("TPIU", "DEVTYPE", "SUB", 4, 4, "read_only"),
]


@pytest.mark.parametrize("name", [REFERENCE, H5_PART, BUILT])
def test_the_trace_names_bare_relies_on_keep_their_bits(name: str) -> None:
    bits = {
        ("ITM", "TCR", "ITMENA"): (0, 1),
        ("ITM", "TCR", "TXENA"): (3, 1),
        ("ITM", "TCR", "SWOENA"): (4, 1),
        ("ITM", "TPR", "PRIVMASK"): (0, 4),
        ("ITM", "LAR", "KEY"): (0, 32),
        ("TPIU", "LAR", "KEY"): (0, 32),
        ("TPIU", "SPPR", "TXMODE"): (0, 2),
        ("TPIU", "ACPR", "PRESCALER"): (0, 13),
        ("TPIU", "FFCR", "ENFCONT"): (1, 1),
        ("TPIU", "FFCR", "TRIGIN"): (8, 1),
    }
    for (peripheral, register, field), (lsb, width) in bits.items():
        found = _field(_register(name, peripheral, register), field)
        assert (found["lsb"], found["width"]) == (lsb, width), (peripheral, register, field)
    ter = _register(name, "ITM", "TER")
    assert (ter["offset"], ter["aliases"]) == (0xE00, ["ITM_TER", "TER0"])
    assert _register(name, "ITM", "STIM0")["offset"] == 0


def test_the_itm_has_thirty_two_stimulus_ports_and_one_trace_enable(source: str) -> None:
    names = [r["name"] for r in _core(source)["ITM"]["registers"]]
    assert [f"STIM{n}" for n in range(32)] == [n for n in names if n.startswith("STIM")]
    assert "TER" in names and "TER1" not in names and "STIM32" not in names
    stim = [r for r in _core(source)["ITM"]["registers"] if r["name"].startswith("STIM")]
    assert [r["offset"] for r in stim] == list(range(0, 0x80, 4))


def test_the_manual_spelling_of_the_trace_registers_is_an_alias(source: str) -> None:
    assert _register(source, "DWT", "CTRL")["aliases"] == ["DWT_CTRL"]
    assert _register(source, "TPIU", "FFCR")["aliases"] == ["TPIU_FFCR"]
    assert _register(source, "TPIU", "TRIGGER").get("aliases") is None
    assert _register(source, "ITM", "INT_ATREADY").get("aliases") is None


@pytest.mark.parametrize(
    ("peripheral", "register", "offset", "acc", "reset", "mask"), TRACE_REGISTERS
)
def test_every_trace_register_states_the_manual_offset_access_reset_and_mask(
    source: str, peripheral: str, register: str, offset: int, acc: str, reset: int, mask: int
) -> None:
    found = _register(source, peripheral, register)
    assert (found["offset"], found["acc"], found["reset"], found["reset_mask"]) == (
        offset,
        acc,
        reset,
        mask,
    )


def test_the_trace_blocks_hold_exactly_the_tabulated_registers(source: str) -> None:
    for peripheral in ("ITM", "DWT", "TPIU"):
        listed = {name for block, name, *_ in TRACE_REGISTERS if block == peripheral}
        described = {r["name"] for r in _core(source)[peripheral]["registers"]}
        assert described == listed
    assert len(TRACE_REGISTERS) == 115


@pytest.mark.parametrize(("peripheral", "register", "field", "lsb", "width", "acc"), TRACE_FIELDS)
def test_every_trace_field_states_the_manual_position_width_and_access(
    source: str, peripheral: str, register: str, field: str, lsb: int, width: int, acc: str
) -> None:
    found = _field(_register(source, peripheral, register), field)
    assert (found["lsb"], found["width"], found["acc"]) == (lsb, width, acc)


def test_the_trace_blocks_hold_exactly_the_tabulated_fields(source: str) -> None:
    for peripheral in ("ITM", "DWT", "TPIU"):
        listed = {
            (register, field) for block, register, field, *_ in TRACE_FIELDS if block == peripheral
        }
        described = {
            (r["name"], f["name"])
            for r in _core(source)[peripheral]["registers"]
            for f in r["fields"]
        }
        assert described - {(f"STIM{n}", "STIMULUS") for n in range(32)} == listed


def test_the_match_flag_of_a_comparator_clears_on_read(source: str) -> None:
    for n in range(4):
        function = _register(source, "DWT", f"FUNCTION{n}")
        assert _field(function, "MATCHED")["on_read"] == "clear"


def test_the_software_locks_are_write_only_words_at_0xfb0(source: str) -> None:
    for peripheral in ("ITM", "TPIU"):
        lar = _register(source, peripheral, "LAR")
        assert (lar["offset"], lar["acc"], lar["width"]) == (0xFB0, "write_only", 32)
        assert _register(source, peripheral, "LSR")["offset"] == 0xFB4


def test_the_software_locks_are_marked_inferred_and_the_comparators_are_not() -> None:
    root = ET.fromstring(TRACE_SVD.read_bytes())
    texts = {
        (p.findtext("name"), r.findtext("name")): r.findtext("description") or ""
        for p in root.iter("peripheral")
        for r in p.iter("register")
    }
    for peripheral in ("ITM", "TPIU"):
        assert "inferred" in texts[(peripheral, "LAR")], peripheral
        assert "inferred" in texts[(peripheral, "LSR")], peripheral
    inferred = {key for key, text in texts.items() if "inferred" in text}
    assert inferred == {("ITM", "LAR"), ("ITM", "LSR"), ("TPIU", "LAR"), ("TPIU", "LSR")}
    blocks = {p.findtext("name"): p.findtext("description") or "" for p in root.iter("peripheral")}
    assert not any("inferred" in text for text in blocks.values())


def test_the_trace_svd_states_every_reset_mask() -> None:
    assert registers_without_mask(TRACE_SVD) == []


def test_the_registers_the_native_itm_window_serves_unprivileged_are_described(source: str) -> None:
    itm = {r["offset"]: r["name"] for r in _core(source)["ITM"]["registers"]}
    reachable = [
        *range(0x000, 0x80, 4),
        0xE00,
        0xE40,
        0xE80,
        0xEF0,
        0xEF8,
        0xF00,
        0xFB0,
        0xFB4,
        0xFBC,
        0xFCC,
        *range(0xFD0, 0x1000, 4),
    ]
    described = [offset for offset in itm if offset in reachable]
    assert {itm[offset] for offset in described if offset < 0x400} == {
        f"STIM{n}" for n in range(32)
    }
    assert max(offset for offset in itm if itm[offset].startswith("STIM")) == 0x7C
    assert {itm[o] for o in described if 0xE00 <= o < 0xE20} == {"TER"}
    assert itm[0xE40] == "TPR" and itm[0xE80] == "TCR"
    assert {o for o in itm if o not in reachable} == set()
    assert {itm[0xEF0], itm[0xEF8], itm[0xF00]} == {"INT_ATREADY", "INT_ATVALID", "ITCTRL"}


def test_the_native_dwt_comparator_slots_match_the_described_registers(source: str) -> None:
    dwt = {r["offset"]: r["name"] for r in _core(source)["DWT"]["registers"]}
    slots = {
        (offset - 0x20) // 8: name
        for offset, name in dwt.items()
        if 0x20 <= offset <= 0x5C and offset & 4 == 0
    }
    assert slots == {
        2 * n + k: name for n in range(4) for k, name in enumerate((f"COMP{n}", f"FUNCTION{n}"))
    }
    assert dwt[0x000] == "CTRL" and dwt[0x004] == "CYCCNT"
    assert (_field(_register(source, "DWT", "CTRL"), "NUMCOMP")["lsb"]) == 28
