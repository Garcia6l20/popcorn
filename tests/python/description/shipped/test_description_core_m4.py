"""The Cortex-M4 `core_peripherals` of every shipped L47x and L48x part."""

import functools
import json
import xml.etree.ElementTree as ET
from pathlib import Path
from typing import Any, cast

import popcorn
import pytest
from popcorn.stm32 import description, mcu
from popcorn.stm32.description._binder import to_mapping
from popcorn.stm32.description._core_peripherals import (
    CoreSources,
    build_core_peripherals,
    find_core_svd,
    registers_without_mask,
)
from popcorn.stm32.description._errors import MissingSource
from popcorn.stm32.description._shipped import shipped_names
from popcorn.stm32.description._sources import default_search_paths

from .composed import composed

ROOT = Path(__file__).parents[4]
SMOKE = ROOT / "tests" / "firmware" / "periph" / "prebuilt" / "l476" / "l4_smoke.elf"
DEMCR = 0xE000_EDFC
TRCENA = 1 << 24
TPIU = 0xE004_0000
UNSERVED = {
    "SSPSR",
    "FSCR",
    "TRIGGER",
    "ITFTTD0",
    "ITFTTD1",
    "ITATBCTR2",
    "ITATBCTR0",
    "ITCTRL",
    "CLAIMSET",
    "CLAIMCLR",
    "PIDR2",
    "PIDR3",
}

Json = dict[str, Any]

REFERENCE = "STM32L476ZGTx"
PARTS = ["STM32L476ZGTx", "STM32L475VGTx", "STM32L486ZGTx"]
NAMES = {"DCB", "DWT", "FPU", "ICB", "ITM", "MPU", "NVIC", "SCB", "SYST", "TPIU"}
BASES = {
    "SYST": 0xE000E010,
    "NVIC": 0xE000E100,
    "SCB": 0xE000ED00,
    "DCB": 0xE000EDF0,
    "MPU": 0xE000ED90,
    "FPU": 0xE000EF34,
    "ICB": 0xE000E000,
    "ITM": 0xE0000000,
    "DWT": 0xE0001000,
    "TPIU": 0xE0040000,
}

BUILT = "built"
CORE_DIR = Path(description.__file__).parent / "core"
PATCH = CORE_DIR / "CM4_patches.toml"
TRACE_SVD = CORE_DIR / "Cortex-M-trace-CM4.svd"
FULL = 0xFFFFFFFF


@functools.cache
def _built() -> Json:
    try:
        svd = find_core_svd("CM4", default_search_paths().svd_dirs)
    except MissingSource as error:
        pytest.skip(f"no ST core SVD: {error}")
    listed = build_core_peripherals("CM4", CoreSources(svd=svd, trace=TRACE_SVD, patches=[PATCH]))
    return {"core": {"cpu": "CM4"}, "core_peripherals": to_mapping(listed)}


@functools.lru_cache(maxsize=3)
def _description(name: str) -> Json:
    if name == BUILT:
        return _built()
    return cast(Json, json.loads(composed(name)))


@pytest.fixture(params=[REFERENCE, BUILT])
def source(request: pytest.FixtureRequest) -> str:
    return cast(str, request.param)


def _core(name: str) -> dict[str, Json]:
    return {p["name"]: p for p in _description(name)["core_peripherals"]}


def _register(name: str, peripheral: str, register: str) -> Json:
    return next(r for r in _core(name)[peripheral]["registers"] if r["name"] == register)


def _field(register: Json, name: str) -> Json:
    return next(f for f in register["fields"] if f["name"] == name)


def _cm4_parts() -> list[str]:
    return [n for n in shipped_names() if n.startswith("STM32L4")]


def test_the_l47x_and_l48x_parts_are_the_cm4_parts() -> None:
    assert len(_cm4_parts()) == 42
    for name in PARTS:
        assert _description(name)["core"]["cpu"] == "CM4"


@pytest.mark.parametrize("name", _cm4_parts())
def test_every_cm4_part_carries_the_same_core_peripherals(name: str) -> None:
    listed = cast(Json, json.loads(composed(name)))["core_peripherals"]
    assert listed == _description(REFERENCE)["core_peripherals"]


def test_the_cm3_parts_carry_a_list_without_the_floating_point_block() -> None:
    assert _description("STM32L151RBTx")["core"]["cpu"] == "CM3"
    cm3 = {p["name"] for p in _description("STM32L151RBTx")["core_peripherals"]}
    assert cm3 == NAMES - {"FPU"}


def test_the_core_peripherals_are_the_ten_blocks_at_their_architectural_bases(source: str) -> None:
    core = _core(source)
    assert set(core) == NAMES
    assert {name: block["base"] for name, block in core.items()} == BASES
    assert all(block["irqs"] == [] and block["cross_rules"] == [] for block in core.values())
    assert all(
        block["ip"] == block["name"] and block["ip_version"] == "" for block in core.values()
    )
    assert [p["base"] for p in _description(source)["core_peripherals"]] == sorted(BASES.values())
    assert not {"SAU", "DIB", "FPE", "Control", "ID", "SysTick", "NVIC_STIR"} & set(core)


def test_no_register_has_a_banked_suffix(source: str) -> None:
    for peripheral in _core(source).values():
        for register in peripheral["registers"]:
            assert not register["name"].endswith(("_S", "_NS")), register["name"]


@pytest.mark.parametrize("name", [*PARTS, BUILT])
def test_the_names_bare_relies_on_keep_their_spelling_bits_and_peripheral(name: str) -> None:
    pend = _field(_register(name, "SCB", "ICSR"), "PENDSVSET")
    assert (pend["lsb"], pend["width"]) == (28, 1)
    pri = _field(_register(name, "SCB", "SHPR3"), "PRI_14")
    assert (pri["lsb"], pri["width"]) == (16, 8)
    stcsr = _register(name, "SYST", "STCSR")
    assert stcsr["aliases"] == ["SYST_CSR"]
    assert [(f["name"], f["lsb"], f["width"]) for f in stcsr["fields"]] == [
        ("COUNTFLAG", 16, 1),
        ("CLKSOURCE", 2, 1),
        ("TICKINT", 1, 1),
        ("ENABLE", 0, 1),
    ]
    assert _field(_register(name, "SYST", "STRVR"), "RELOAD")["width"] == 24
    assert _field(_register(name, "SYST", "STCVR"), "CURRENT")["lsb"] == 0
    demcr = _register(name, "DCB", "DEMCR")
    assert (_field(demcr, "TRCENA")["lsb"], demcr["acc"]) == (24, "read_write")
    nvic = {r["name"]: r for r in _core(name)["NVIC"]["registers"]}
    assert {f"ISER{n}" for n in range(8)} | {f"ICER{n}" for n in range(8)} <= set(nvic)
    assert nvic["ISER0"]["offset"] == 0
    assert nvic["STIR"]["offset"] == 0xE00
    assert [r["name"] for r in _core(name)["NVIC"]["registers"]].count("STIR") == 1
    assert _register(name, "FPU", "FPCCR")["offset"] == 0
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
    assert _register(name, "ITM", "STIM0")["offset"] == 0


@pytest.mark.parametrize("name", [*PARTS, BUILT])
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


def test_every_register_ends_inside_its_peripheral(source: str) -> None:
    for name, block in _core(source).items():
        for register in block["registers"]:
            assert register["offset"] + register["width"] // 8 <= block["size"], (
                name,
                register["name"],
            )


def test_the_restructured_st_blocks_hold_the_architectural_registers(source: str) -> None:
    assert {r["name"]: r["offset"] for r in _core(source)["ICB"]["registers"]} == {
        "ICTR": 4,
        "ACTLR": 8,
    }
    assert {r["name"]: r["offset"] for r in _core(source)["DCB"]["registers"]} == {
        "DHCSR": 0,
        "DCRSR": 4,
        "DCRDR": 8,
        "DEMCR": 0xC,
    }
    scb = {r["name"]: r["offset"] for r in _core(source)["SCB"]["registers"]}
    assert scb["CPUID"] == 0 and scb["ICSR"] == 4 and scb["VTOR"] == 8 and scb["AIRCR"] == 0xC
    assert scb["ID_PFR0"] == 0x40 and scb["ID_ISAR4"] == 0x70 and scb["CPACR"] == 0x88
    assert "ACTLR" not in scb and "DEMCR" not in scb and "STIR" not in scb
    assert len(scb) == 30
    fpu = {r["name"]: r["offset"] for r in _core(source)["FPU"]["registers"]}
    assert fpu == {"FPCCR": 0, "FPCAR": 4, "FPDSCR": 8, "MVFR0": 0xC, "MVFR1": 0x10}
    actlr = {f["name"]: f["lsb"] for f in _register(source, "ICB", "ACTLR")["fields"]}
    assert (actlr["DISOOFP"], actlr["DISFPCA"]) == (9, 8)
    assert [f["name"] for f in _register(source, "SCB", "VTOR")["fields"]] == ["TBLOFF"]
    assert "VECTKEYSTAT" not in {f["name"] for f in _register(source, "SCB", "AIRCR")["fields"]}


SYSTEM_REGISTERS = [
    ("ICB", "ICTR", 0x4, "read_only", 0x0, 0x0),
    ("ICB", "ACTLR", 0x8, "read_write", 0x0, FULL),
    ("SYST", "STCSR", 0x0, "read_write", 0x0, FULL),
    ("SYST", "STRVR", 0x4, "read_write", 0x0, 0x0),
    ("SYST", "STCVR", 0x8, "read_write", 0x0, 0x0),
    ("SYST", "STCR", 0xC, "read_only", 0x0, 0x0),
    ("SCB", "CPUID", 0x0, "read_only", 0x410FC240, 0xFF0FFFF0),
    ("SCB", "ICSR", 0x4, "read_write", 0x0, FULL),
    ("SCB", "VTOR", 0x8, "read_write", 0x0, FULL),
    ("SCB", "AIRCR", 0xC, "read_write", 0x0, 0x706),
    ("SCB", "SCR", 0x10, "read_write", 0x0, FULL),
    ("SCB", "CCR", 0x14, "read_write", 0x200, FULL),
    ("SCB", "SHPR1", 0x18, "read_write", 0x0, FULL),
    ("SCB", "SHPR2", 0x1C, "read_write", 0x0, FULL),
    ("SCB", "SHPR3", 0x20, "read_write", 0x0, FULL),
    ("SCB", "SHCSR", 0x24, "read_write", 0x0, FULL),
    ("SCB", "CFSR", 0x28, "read_write", 0x0, FULL),
    ("SCB", "HFSR", 0x2C, "read_write", 0x0, FULL),
    ("SCB", "DFSR", 0x30, "read_write", 0x0, FULL),
    ("SCB", "MMFAR", 0x34, "read_write", 0x0, 0x0),
    ("SCB", "BFAR", 0x38, "read_write", 0x0, 0x0),
    ("SCB", "AFSR", 0x3C, "read_write", 0x0, FULL),
    ("SCB", "ID_PFR0", 0x40, "read_only", 0x30, FULL),
    ("SCB", "ID_PFR1", 0x44, "read_only", 0x200, FULL),
    ("SCB", "ID_DFR0", 0x48, "read_only", 0x100000, FULL),
    ("SCB", "ID_AFR0", 0x4C, "read_only", 0x0, FULL),
    ("SCB", "ID_MMFR0", 0x50, "read_only", 0x100030, FULL),
    ("SCB", "ID_MMFR1", 0x54, "read_only", 0x0, FULL),
    ("SCB", "ID_MMFR2", 0x58, "read_only", 0x1000000, FULL),
    ("SCB", "ID_MMFR3", 0x5C, "read_only", 0x0, FULL),
    ("SCB", "ID_ISAR0", 0x60, "read_only", 0x1141110, FULL),
    ("SCB", "ID_ISAR1", 0x64, "read_only", 0x2112000, FULL),
    ("SCB", "ID_ISAR2", 0x68, "read_only", 0x21232231, FULL),
    ("SCB", "ID_ISAR3", 0x6C, "read_only", 0x1111131, FULL),
    ("SCB", "ID_ISAR4", 0x70, "read_only", 0x1310132, FULL),
    ("SCB", "CPACR", 0x88, "read_write", 0x0, 0x0),
    ("MPU", "TYPE", 0x0, "read_only", 0x800, FULL),
    ("MPU", "CTRL", 0x4, "read_write", 0x0, FULL),
    ("MPU", "RNR", 0x8, "read_write", 0x0, FULL),
    ("MPU", "RBAR", 0xC, "read_write", 0x0, FULL),
    ("MPU", "RASR", 0x10, "read_write", 0x0, FULL),
    ("MPU", "RBAR_A1", 0x14, "read_write", 0x0, FULL),
    ("MPU", "RASR_A1", 0x18, "read_write", 0x0, FULL),
    ("MPU", "RBAR_A2", 0x1C, "read_write", 0x0, FULL),
    ("MPU", "RASR_A2", 0x20, "read_write", 0x0, FULL),
    ("MPU", "RBAR_A3", 0x24, "read_write", 0x0, FULL),
    ("MPU", "RASR_A3", 0x28, "read_write", 0x0, FULL),
    ("DCB", "DHCSR", 0x0, "read_write", 0x0, FULL),
    ("DCB", "DCRSR", 0x4, "write_only", 0x0, 0x0),
    ("DCB", "DCRDR", 0x8, "read_write", 0x0, 0x0),
    ("DCB", "DEMCR", 0xC, "read_write", 0x0, FULL),
    ("FPU", "FPCCR", 0x0, "read_write", 0xC0000000, FULL),
    ("FPU", "FPCAR", 0x4, "read_write", 0x0, 0x0),
    ("FPU", "FPDSCR", 0x8, "read_write", 0x0, FULL),
    ("FPU", "MVFR0", 0xC, "read_only", 0x10110021, FULL),
    ("FPU", "MVFR1", 0x10, "read_only", 0x11000011, FULL),
    ("NVIC", "STIR", 0xE00, "write_only", 0x0, FULL),
    *[
        ("NVIC", f"{kind}{n}", base + 4 * n, access, 0x0, FULL)
        for kind, base, access, count in (
            ("ISER", 0x000, "read_write", 8),
            ("ICER", 0x080, "read_write", 8),
            ("ISPR", 0x100, "read_write", 8),
            ("ICPR", 0x180, "read_write", 8),
            ("IABR", 0x200, "read_only", 8),
            ("IPR", 0x300, "read_write", 60),
        )
        for n in range(count)
    ],
]

SYSTEM_FIELDS = [
    ("ICB", "ICTR", "INTLINESNUM", 0, 4, "read_only"),
    ("ICB", "ACTLR", "DISMCYCINT", 0, 1, "read_write"),
    ("ICB", "ACTLR", "DISDEFWBUF", 1, 1, "read_write"),
    ("ICB", "ACTLR", "DISFOLD", 2, 1, "read_write"),
    ("ICB", "ACTLR", "DISFPCA", 8, 1, "read_write"),
    ("ICB", "ACTLR", "DISOOFP", 9, 1, "read_write"),
    ("SYST", "STCSR", "ENABLE", 0, 1, "read_write"),
    ("SYST", "STCSR", "TICKINT", 1, 1, "read_write"),
    ("SYST", "STCSR", "CLKSOURCE", 2, 1, "read_write"),
    ("SYST", "STCSR", "COUNTFLAG", 16, 1, "read_only"),
    ("SYST", "STRVR", "RELOAD", 0, 24, "read_write"),
    ("SYST", "STCVR", "CURRENT", 0, 24, "read_write"),
    ("SYST", "STCR", "TENMS", 0, 24, "read_only"),
    ("SYST", "STCR", "SKEW", 30, 1, "read_only"),
    ("SYST", "STCR", "NOREF", 31, 1, "read_only"),
    ("SCB", "CPUID", "Revision", 0, 4, "read_only"),
    ("SCB", "CPUID", "Partno", 4, 12, "read_only"),
    ("SCB", "CPUID", "Constant", 16, 4, "read_only"),
    ("SCB", "CPUID", "Variant", 20, 4, "read_only"),
    ("SCB", "CPUID", "Implementer", 24, 8, "read_only"),
    ("SCB", "ICSR", "VECTACTIVE", 0, 9, "read_only"),
    ("SCB", "ICSR", "RETTOBASE", 11, 1, "read_only"),
    ("SCB", "ICSR", "VECTPENDING", 12, 9, "read_only"),
    ("SCB", "ICSR", "ISRPENDING", 22, 1, "read_only"),
    ("SCB", "ICSR", "ISRPREEMPT", 23, 1, "read_only"),
    ("SCB", "ICSR", "PENDSTCLR", 25, 1, "write_only"),
    ("SCB", "ICSR", "PENDSTSET", 26, 1, "read_write"),
    ("SCB", "ICSR", "PENDSVCLR", 27, 1, "write_only"),
    ("SCB", "ICSR", "PENDSVSET", 28, 1, "read_write"),
    ("SCB", "ICSR", "NMIPENDSET", 31, 1, "read_write"),
    ("SCB", "VTOR", "TBLOFF", 7, 25, "read_write"),
    ("SCB", "AIRCR", "VECTCLRACTIVE", 1, 1, "write_only"),
    ("SCB", "AIRCR", "SYSRESETREQ", 2, 1, "read_write"),
    ("SCB", "AIRCR", "PRIGROUP", 8, 3, "read_write"),
    ("SCB", "AIRCR", "ENDIANNESS", 15, 1, "read_only"),
    ("SCB", "AIRCR", "VECTKEY", 16, 16, "read_write"),
    ("SCB", "SCR", "SLEEPONEXIT", 1, 1, "read_write"),
    ("SCB", "SCR", "SLEEPDEEP", 2, 1, "read_write"),
    ("SCB", "SCR", "SEVONPEND", 4, 1, "read_write"),
    ("SCB", "CCR", "NONBASETHRDENA", 0, 1, "read_write"),
    ("SCB", "CCR", "USERSETMPEND", 1, 1, "read_write"),
    ("SCB", "CCR", "UNALIGN_TRP", 3, 1, "read_write"),
    ("SCB", "CCR", "DIV_0_TRP", 4, 1, "read_write"),
    ("SCB", "CCR", "BFHFNMIGN", 8, 1, "read_write"),
    ("SCB", "CCR", "STKALIGN", 9, 1, "read_write"),
    ("SCB", "SHPR1", "PRI_4", 0, 8, "read_write"),
    ("SCB", "SHPR1", "PRI_5", 8, 8, "read_write"),
    ("SCB", "SHPR1", "PRI_6", 16, 8, "read_write"),
    ("SCB", "SHPR1", "PRI_7", 24, 8, "read_write"),
    ("SCB", "SHPR2", "PRI_8", 0, 8, "read_write"),
    ("SCB", "SHPR2", "PRI_9", 8, 8, "read_write"),
    ("SCB", "SHPR2", "PRI_10", 16, 8, "read_write"),
    ("SCB", "SHPR2", "PRI_11", 24, 8, "read_write"),
    ("SCB", "SHPR3", "PRI_12", 0, 8, "read_write"),
    ("SCB", "SHPR3", "PRI_13", 8, 8, "read_write"),
    ("SCB", "SHPR3", "PRI_14", 16, 8, "read_write"),
    ("SCB", "SHPR3", "PRI_15", 24, 8, "read_write"),
    ("SCB", "SHCSR", "MEMFAULTACT", 0, 1, "read_write"),
    ("SCB", "SHCSR", "BUSFAULTACT", 1, 1, "read_write"),
    ("SCB", "SHCSR", "USGFAULTACT", 3, 1, "read_write"),
    ("SCB", "SHCSR", "SVCALLACT", 7, 1, "read_write"),
    ("SCB", "SHCSR", "MONITORACT", 8, 1, "read_write"),
    ("SCB", "SHCSR", "PENDSVACT", 10, 1, "read_write"),
    ("SCB", "SHCSR", "SYSTICKACT", 11, 1, "read_write"),
    ("SCB", "SHCSR", "USGFAULTPENDED", 12, 1, "read_write"),
    ("SCB", "SHCSR", "MEMFAULTPENDED", 13, 1, "read_write"),
    ("SCB", "SHCSR", "BUSFAULTPENDED", 14, 1, "read_write"),
    ("SCB", "SHCSR", "SVCALLPENDED", 15, 1, "read_write"),
    ("SCB", "SHCSR", "MEMFAULTENA", 16, 1, "read_write"),
    ("SCB", "SHCSR", "BUSFAULTENA", 17, 1, "read_write"),
    ("SCB", "SHCSR", "USGFAULTENA", 18, 1, "read_write"),
    ("SCB", "CFSR", "IACCVIOL", 0, 1, "read_write"),
    ("SCB", "CFSR", "DACCVIOL", 1, 1, "read_write"),
    ("SCB", "CFSR", "MUNSTKERR", 3, 1, "read_write"),
    ("SCB", "CFSR", "MSTKERR", 4, 1, "read_write"),
    ("SCB", "CFSR", "MLSPERR", 5, 1, "read_write"),
    ("SCB", "CFSR", "MMARVALID", 7, 1, "read_write"),
    ("SCB", "CFSR", "IBUSERR", 8, 1, "read_write"),
    ("SCB", "CFSR", "PRECISERR", 9, 1, "read_write"),
    ("SCB", "CFSR", "IMPRECISERR", 10, 1, "read_write"),
    ("SCB", "CFSR", "UNSTKERR", 11, 1, "read_write"),
    ("SCB", "CFSR", "STKERR", 12, 1, "read_write"),
    ("SCB", "CFSR", "LSPERR", 13, 1, "read_write"),
    ("SCB", "CFSR", "BFARVALID", 15, 1, "read_write"),
    ("SCB", "CFSR", "UNDEFINSTR", 16, 1, "read_write"),
    ("SCB", "CFSR", "INVSTATE", 17, 1, "read_write"),
    ("SCB", "CFSR", "INVPC", 18, 1, "read_write"),
    ("SCB", "CFSR", "NOCP", 19, 1, "read_write"),
    ("SCB", "CFSR", "UNALIGNED", 24, 1, "read_write"),
    ("SCB", "CFSR", "DIVBYZERO", 25, 1, "read_write"),
    ("SCB", "HFSR", "VECTTBL", 1, 1, "read_write"),
    ("SCB", "HFSR", "FORCED", 30, 1, "read_write"),
    ("SCB", "HFSR", "DEBUGEVT", 31, 1, "read_write"),
    ("SCB", "DFSR", "HALTED", 0, 1, "read_write"),
    ("SCB", "DFSR", "BKPT", 1, 1, "read_write"),
    ("SCB", "DFSR", "DWTTRAP", 2, 1, "read_write"),
    ("SCB", "DFSR", "VCATCH", 3, 1, "read_write"),
    ("SCB", "DFSR", "EXTERNAL", 4, 1, "read_write"),
    ("SCB", "ID_PFR0", "State1", 4, 4, "read_only"),
    ("SCB", "ID_PFR1", "M_Profile", 8, 4, "read_only"),
    ("SCB", "ID_DFR0", "M_Profile", 20, 4, "read_only"),
    ("SCB", "ID_MMFR0", "PMSA", 4, 4, "read_only"),
    ("SCB", "ID_MMFR0", "Outermost_shareability", 8, 4, "read_only"),
    ("SCB", "ID_MMFR0", "Shareability_levels", 12, 4, "read_only"),
    ("SCB", "ID_MMFR0", "Auxiliary_registers", 20, 4, "read_only"),
    ("SCB", "ID_MMFR2", "WFI", 24, 4, "read_only"),
    ("SCB", "ID_ISAR0", "BitCount_instrs", 4, 4, "read_only"),
    ("SCB", "ID_ISAR0", "Bitfield_instrs", 8, 4, "read_only"),
    ("SCB", "ID_ISAR0", "CmpBranch_instrs", 12, 4, "read_only"),
    ("SCB", "ID_ISAR0", "Coproc_instrs", 16, 4, "read_only"),
    ("SCB", "ID_ISAR0", "Debug_instrs", 20, 4, "read_only"),
    ("SCB", "ID_ISAR0", "Divide_instrs", 24, 4, "read_only"),
    ("SCB", "ID_ISAR1", "Extend_instrs", 12, 4, "read_only"),
    ("SCB", "ID_ISAR1", "IfThen_instrs", 16, 4, "read_only"),
    ("SCB", "ID_ISAR1", "Immediate_instrs", 20, 4, "read_only"),
    ("SCB", "ID_ISAR1", "Interwork_instrs", 24, 4, "read_only"),
    ("SCB", "ID_ISAR2", "LoadStore_instrs", 0, 4, "read_only"),
    ("SCB", "ID_ISAR2", "MemHint_instrs", 4, 4, "read_only"),
    ("SCB", "ID_ISAR2", "MultiAccessInt_instrs", 8, 4, "read_only"),
    ("SCB", "ID_ISAR2", "Mult_instrs", 12, 4, "read_only"),
    ("SCB", "ID_ISAR2", "MultS_instrs", 16, 4, "read_only"),
    ("SCB", "ID_ISAR2", "MultU_instrs", 20, 4, "read_only"),
    ("SCB", "ID_ISAR2", "Reversal_instrs", 28, 4, "read_only"),
    ("SCB", "ID_ISAR3", "Saturate_instrs", 0, 4, "read_only"),
    ("SCB", "ID_ISAR3", "SIMD_instrs", 4, 4, "read_only"),
    ("SCB", "ID_ISAR3", "SVC_instrs", 8, 4, "read_only"),
    ("SCB", "ID_ISAR3", "SynchPrim_instrs", 12, 4, "read_only"),
    ("SCB", "ID_ISAR3", "TabBranch_instrs", 16, 4, "read_only"),
    ("SCB", "ID_ISAR3", "ThumbCopy_instrs", 20, 4, "read_only"),
    ("SCB", "ID_ISAR3", "TrueNOP_instrs", 24, 4, "read_only"),
    ("SCB", "ID_ISAR4", "Unpriv_instrs", 0, 4, "read_only"),
    ("SCB", "ID_ISAR4", "WithShifts_instrs", 4, 4, "read_only"),
    ("SCB", "ID_ISAR4", "Writeback_instrs", 8, 4, "read_only"),
    ("SCB", "ID_ISAR4", "Barrier_instrs", 16, 4, "read_only"),
    ("SCB", "ID_ISAR4", "SynchPrim_instrs_frac", 20, 4, "read_only"),
    ("SCB", "ID_ISAR4", "PSR_M_instrs", 24, 4, "read_only"),
    ("SCB", "CPACR", "CP0", 0, 2, "read_write"),
    ("SCB", "CPACR", "CP1", 2, 2, "read_write"),
    ("SCB", "CPACR", "CP2", 4, 2, "read_write"),
    ("SCB", "CPACR", "CP3", 6, 2, "read_write"),
    ("SCB", "CPACR", "CP4", 8, 2, "read_write"),
    ("SCB", "CPACR", "CP5", 10, 2, "read_write"),
    ("SCB", "CPACR", "CP6", 12, 2, "read_write"),
    ("SCB", "CPACR", "CP7", 14, 2, "read_write"),
    ("SCB", "CPACR", "CP10", 20, 2, "read_write"),
    ("SCB", "CPACR", "CP11", 22, 2, "read_write"),
    ("MPU", "TYPE", "SEPARATE", 0, 1, "read_only"),
    ("MPU", "TYPE", "DREGION", 8, 8, "read_only"),
    ("MPU", "TYPE", "IREGION", 16, 8, "read_only"),
    ("MPU", "CTRL", "ENABLE", 0, 1, "read_write"),
    ("MPU", "CTRL", "HFNMIENA", 1, 1, "read_write"),
    ("MPU", "CTRL", "PRIVDEFENA", 2, 1, "read_write"),
    ("MPU", "RNR", "REGION", 0, 8, "read_write"),
    ("MPU", "RBAR", "REGION", 0, 4, "read_write"),
    ("MPU", "RBAR", "VALID", 4, 1, "write_only"),
    ("MPU", "RBAR", "ADDR", 5, 27, "read_write"),
    ("MPU", "RASR", "ENABLE", 0, 1, "read_write"),
    ("MPU", "RASR", "SIZE", 1, 5, "read_write"),
    ("MPU", "RASR", "SRD", 8, 8, "read_write"),
    ("MPU", "RASR", "B", 16, 1, "read_write"),
    ("MPU", "RASR", "C", 17, 1, "read_write"),
    ("MPU", "RASR", "S", 18, 1, "read_write"),
    ("MPU", "RASR", "TEX", 19, 3, "read_write"),
    ("MPU", "RASR", "AP", 24, 3, "read_write"),
    ("MPU", "RASR", "XN", 28, 1, "read_write"),
    ("MPU", "RBAR_A1", "REGION", 0, 4, "read_write"),
    ("MPU", "RBAR_A1", "VALID", 4, 1, "write_only"),
    ("MPU", "RBAR_A1", "ADDR", 5, 27, "read_write"),
    ("MPU", "RASR_A1", "ENABLE", 0, 1, "read_write"),
    ("MPU", "RASR_A1", "SIZE", 1, 5, "read_write"),
    ("MPU", "RASR_A1", "SRD", 8, 8, "read_write"),
    ("MPU", "RASR_A1", "B", 16, 1, "read_write"),
    ("MPU", "RASR_A1", "C", 17, 1, "read_write"),
    ("MPU", "RASR_A1", "S", 18, 1, "read_write"),
    ("MPU", "RASR_A1", "TEX", 19, 3, "read_write"),
    ("MPU", "RASR_A1", "AP", 24, 3, "read_write"),
    ("MPU", "RASR_A1", "XN", 28, 1, "read_write"),
    ("MPU", "RBAR_A2", "REGION", 0, 4, "read_write"),
    ("MPU", "RBAR_A2", "VALID", 4, 1, "write_only"),
    ("MPU", "RBAR_A2", "ADDR", 5, 27, "read_write"),
    ("MPU", "RASR_A2", "ENABLE", 0, 1, "read_write"),
    ("MPU", "RASR_A2", "SIZE", 1, 5, "read_write"),
    ("MPU", "RASR_A2", "SRD", 8, 8, "read_write"),
    ("MPU", "RASR_A2", "B", 16, 1, "read_write"),
    ("MPU", "RASR_A2", "C", 17, 1, "read_write"),
    ("MPU", "RASR_A2", "S", 18, 1, "read_write"),
    ("MPU", "RASR_A2", "TEX", 19, 3, "read_write"),
    ("MPU", "RASR_A2", "AP", 24, 3, "read_write"),
    ("MPU", "RASR_A2", "XN", 28, 1, "read_write"),
    ("MPU", "RBAR_A3", "REGION", 0, 4, "read_write"),
    ("MPU", "RBAR_A3", "VALID", 4, 1, "write_only"),
    ("MPU", "RBAR_A3", "ADDR", 5, 27, "read_write"),
    ("MPU", "RASR_A3", "ENABLE", 0, 1, "read_write"),
    ("MPU", "RASR_A3", "SIZE", 1, 5, "read_write"),
    ("MPU", "RASR_A3", "SRD", 8, 8, "read_write"),
    ("MPU", "RASR_A3", "B", 16, 1, "read_write"),
    ("MPU", "RASR_A3", "C", 17, 1, "read_write"),
    ("MPU", "RASR_A3", "S", 18, 1, "read_write"),
    ("MPU", "RASR_A3", "TEX", 19, 3, "read_write"),
    ("MPU", "RASR_A3", "AP", 24, 3, "read_write"),
    ("MPU", "RASR_A3", "XN", 28, 1, "read_write"),
    ("DCB", "DHCSR", "C_DEBUGEN", 0, 1, "read_write"),
    ("DCB", "DHCSR", "C_HALT", 1, 1, "read_write"),
    ("DCB", "DHCSR", "C_STEP", 2, 1, "read_write"),
    ("DCB", "DHCSR", "C_MASKINTS", 3, 1, "read_write"),
    ("DCB", "DHCSR", "C_SNAPSTALL", 5, 1, "read_write"),
    ("DCB", "DHCSR", "S_REGRDY", 16, 1, "read_only"),
    ("DCB", "DHCSR", "S_HALT", 17, 1, "read_only"),
    ("DCB", "DHCSR", "S_SLEEP", 18, 1, "read_only"),
    ("DCB", "DHCSR", "S_LOCKUP", 19, 1, "read_only"),
    ("DCB", "DHCSR", "S_RETIRE_ST", 24, 1, "read_only"),
    ("DCB", "DHCSR", "S_RESET_ST", 25, 1, "read_only"),
    ("DCB", "DCRSR", "REGSEL", 0, 7, "write_only"),
    ("DCB", "DCRSR", "REGWnR", 16, 1, "write_only"),
    ("DCB", "DCRDR", "DBGTMP", 0, 32, "read_write"),
    ("DCB", "DEMCR", "VC_CORERESET", 0, 1, "read_write"),
    ("DCB", "DEMCR", "VC_MMERR", 4, 1, "read_write"),
    ("DCB", "DEMCR", "VC_NOCPERR", 5, 1, "read_write"),
    ("DCB", "DEMCR", "VC_CHKERR", 6, 1, "read_write"),
    ("DCB", "DEMCR", "VC_STATERR", 7, 1, "read_write"),
    ("DCB", "DEMCR", "VC_BUSERR", 8, 1, "read_write"),
    ("DCB", "DEMCR", "VC_INTERR", 9, 1, "read_write"),
    ("DCB", "DEMCR", "VC_HARDERR", 10, 1, "read_write"),
    ("DCB", "DEMCR", "MON_EN", 16, 1, "read_write"),
    ("DCB", "DEMCR", "MON_PEND", 17, 1, "read_write"),
    ("DCB", "DEMCR", "MON_STEP", 18, 1, "read_write"),
    ("DCB", "DEMCR", "MON_REQ", 19, 1, "read_write"),
    ("DCB", "DEMCR", "TRCENA", 24, 1, "read_write"),
    ("FPU", "FPCCR", "LSPACT", 0, 1, "read_write"),
    ("FPU", "FPCCR", "USER", 1, 1, "read_write"),
    ("FPU", "FPCCR", "THREAD", 3, 1, "read_write"),
    ("FPU", "FPCCR", "HFRDY", 4, 1, "read_write"),
    ("FPU", "FPCCR", "MMRDY", 5, 1, "read_write"),
    ("FPU", "FPCCR", "BFRDY", 6, 1, "read_write"),
    ("FPU", "FPCCR", "MONRDY", 8, 1, "read_write"),
    ("FPU", "FPCCR", "LSPEN", 30, 1, "read_write"),
    ("FPU", "FPCCR", "ASPEN", 31, 1, "read_write"),
    ("FPU", "FPDSCR", "RMode", 22, 2, "read_write"),
    ("FPU", "FPDSCR", "FZ", 24, 1, "read_write"),
    ("FPU", "FPDSCR", "DN", 25, 1, "read_write"),
    ("FPU", "FPDSCR", "AHP", 26, 1, "read_write"),
    ("FPU", "MVFR0", "A_SIMD", 0, 4, "read_only"),
    ("FPU", "MVFR0", "Single_precision", 4, 4, "read_only"),
    ("FPU", "MVFR0", "Double_precision", 8, 4, "read_only"),
    ("FPU", "MVFR0", "FP_exception_trapping", 12, 4, "read_only"),
    ("FPU", "MVFR0", "Divide", 16, 4, "read_only"),
    ("FPU", "MVFR0", "Square_root", 20, 4, "read_only"),
    ("FPU", "MVFR0", "Short_vectors", 24, 4, "read_only"),
    ("FPU", "MVFR0", "FP_Rounding_modes", 28, 4, "read_only"),
    ("FPU", "MVFR1", "FtZ", 0, 4, "read_only"),
    ("FPU", "MVFR1", "D_NaN", 4, 4, "read_only"),
    ("FPU", "MVFR1", "FP_HPFP", 24, 4, "read_only"),
    ("FPU", "MVFR1", "FP_fused_MAC", 28, 4, "read_only"),
]


@pytest.mark.parametrize(
    ("peripheral", "register", "offset", "acc", "reset", "mask"), SYSTEM_REGISTERS
)
def test_every_system_register_states_the_manual_offset_access_reset_and_mask(
    source: str, peripheral: str, register: str, offset: int, acc: str, reset: int, mask: int
) -> None:
    found = _register(source, peripheral, register)
    assert (found["offset"], found["acc"], found["reset"], found["reset_mask"]) == (
        offset,
        acc,
        reset,
        mask,
    )


def test_the_system_blocks_hold_exactly_the_tabulated_registers(source: str) -> None:
    for peripheral in ("ICB", "SYST", "SCB", "MPU", "DCB", "FPU", "NVIC"):
        listed = {name for block, name, *_ in SYSTEM_REGISTERS if block == peripheral}
        described = {r["name"] for r in _core(source)[peripheral]["registers"]}
        assert described == listed, peripheral


@pytest.mark.parametrize(("peripheral", "register", "field", "lsb", "width", "acc"), SYSTEM_FIELDS)
def test_every_tabulated_system_field_states_the_manual_position_width_and_access(
    source: str, peripheral: str, register: str, field: str, lsb: int, width: int, acc: str
) -> None:
    found = _field(_register(source, peripheral, register), field)
    assert (found["lsb"], found["width"], found["acc"]) == (lsb, width, acc)


def test_the_fields_of_the_registers_with_a_table_are_exactly_the_tabulated_ones(
    source: str,
) -> None:
    tabulated = {(p, r) for p, r, *_ in SYSTEM_FIELDS}
    for peripheral, register in tabulated:
        listed = {f for p, r, f, *_ in SYSTEM_FIELDS if (p, r) == (peripheral, register)}
        described = {f["name"] for f in _register(source, peripheral, register)["fields"]}
        assert described == listed, (peripheral, register)


NVIC_FIELDS = {
    "ISER": [("SETENA", 0, 32)],
    "ICER": [("CLRENA", 0, 32)],
    "ISPR": [("SETPEND", 0, 32)],
    "ICPR": [("CLRPEND", 0, 32)],
    "IABR": [("ACTIVE", 0, 32)],
    "IPR": [("PRI_N0", 0, 8), ("PRI_N1", 8, 8), ("PRI_N2", 16, 8), ("PRI_N3", 24, 8)],
}


def test_every_nvic_array_register_has_the_fields_of_its_kind(source: str) -> None:
    for register in _core(source)["NVIC"]["registers"]:
        kind = register["name"].rstrip("0123456789")
        expected = [("INTID", 0, 9)] if kind == "STIR" else NVIC_FIELDS[kind]
        found = sorted((f["name"], f["lsb"], f["width"]) for f in register["fields"])
        assert found == sorted(expected), register["name"]


def test_every_register_with_fields_is_tabulated_and_every_other_one_has_none(source: str) -> None:
    tabulated = {(p, r) for p, r, *_ in SYSTEM_FIELDS} | {(p, r) for p, r, *_ in TRACE_FIELDS}
    for peripheral, block in _core(source).items():
        if peripheral == "NVIC":
            continue
        for register in block["registers"]:
            has = bool(register["fields"])
            key = (peripheral, register["name"])
            stimulus = peripheral == "ITM" and register["name"].startswith("STIM")
            assert has == (key in tabulated or stimulus), key


READ_CLEAR = {
    ("SYST", "STCSR", "COUNTFLAG"),
    ("DCB", "DHCSR", "S_RETIRE_ST"),
    ("DCB", "DHCSR", "S_RESET_ST"),
    *{("DWT", f"FUNCTION{n}", "MATCHED") for n in range(4)},
}


def test_only_the_sticky_flags_a_read_clears_carry_a_read_action(source: str) -> None:
    for peripheral, block in _core(source).items():
        for register in block["registers"]:
            for field in register["fields"]:
                key = (peripheral, register["name"], field["name"])
                assert (field["on_read"] == "clear") == (key in READ_CLEAR), key


def test_a_field_name_is_used_once_in_a_register(source: str) -> None:
    for peripheral, block in _core(source).items():
        for register in block["registers"]:
            names = [f["name"] for f in register["fields"]]
            assert len(names) == len(set(names)), (peripheral, register["name"])


def test_the_mpu_region_base_registers_read_zero_in_valid(source: str) -> None:
    for name in ("RBAR", "RBAR_A1", "RBAR_A2", "RBAR_A3"):
        assert _field(_register(source, "MPU", name), "VALID")["acc"] == "write_only"


TRACE_STIMULUS = [("ITM", f"STIM{n}", 4 * n, "read_write", 0x0, 0x0) for n in range(32)]

TRACE_REGISTERS = [
    *TRACE_STIMULUS,
    ("ITM", "TER", 0xE00, "read_write", 0x0, 0xFFFFFFFF),
    ("ITM", "TPR", 0xE40, "read_write", 0x0, 0xFFFFFFFF),
    ("ITM", "TCR", 0xE80, "read_write", 0x0, 0xFFFFFFFF),
    ("ITM", "LAR", 0xFB0, "write_only", 0x0, 0x0),
    ("ITM", "LSR", 0xFB4, "read_only", 0x0, 0x0),
    ("ITM", "PIDR4", 0xFD0, "read_only", 0x4, 0xFFFFFFFF),
    ("ITM", "PIDR5", 0xFD4, "read_only", 0x0, 0xFFFFFFFF),
    ("ITM", "PIDR6", 0xFD8, "read_only", 0x0, 0xFFFFFFFF),
    ("ITM", "PIDR7", 0xFDC, "read_only", 0x0, 0xFFFFFFFF),
    ("ITM", "PIDR0", 0xFE0, "read_only", 0x1, 0xFFFFFFFF),
    ("ITM", "PIDR1", 0xFE4, "read_only", 0xB0, 0xFFFFFFFF),
    ("ITM", "PIDR2", 0xFE8, "read_only", 0x3B, FULL),
    ("ITM", "PIDR3", 0xFEC, "read_only", 0x0, FULL),
    ("ITM", "CIDR0", 0xFF0, "read_only", 0xD, 0xFFFFFFFF),
    ("ITM", "CIDR1", 0xFF4, "read_only", 0xE0, 0xFFFFFFFF),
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
    ("DWT", "MASK0", 0x24, "read_write", 0x0, 0x0),
    ("DWT", "FUNCTION0", 0x28, "read_write", 0x0, 0xFFFFFFFF),
    ("DWT", "COMP1", 0x30, "read_write", 0x0, 0x0),
    ("DWT", "MASK1", 0x34, "read_write", 0x0, 0x0),
    ("DWT", "FUNCTION1", 0x38, "read_write", 0x0, 0xFFFFFFFF),
    ("DWT", "COMP2", 0x40, "read_write", 0x0, 0x0),
    ("DWT", "MASK2", 0x44, "read_write", 0x0, 0x0),
    ("DWT", "FUNCTION2", 0x48, "read_write", 0x0, 0xFFFFFFFF),
    ("DWT", "COMP3", 0x50, "read_write", 0x0, 0x0),
    ("DWT", "MASK3", 0x54, "read_write", 0x0, 0x0),
    ("DWT", "FUNCTION3", 0x58, "read_write", 0x0, 0xFFFFFFFF),
    ("DWT", "PIDR4", 0xFD0, "read_only", 0x4, 0xFFFFFFFF),
    ("DWT", "PIDR5", 0xFD4, "read_only", 0x0, 0xFFFFFFFF),
    ("DWT", "PIDR6", 0xFD8, "read_only", 0x0, 0xFFFFFFFF),
    ("DWT", "PIDR7", 0xFDC, "read_only", 0x0, 0xFFFFFFFF),
    ("DWT", "PIDR0", 0xFE0, "read_only", 0x2, 0xFFFFFFFF),
    ("DWT", "PIDR1", 0xFE4, "read_only", 0xB0, 0xFFFFFFFF),
    ("DWT", "PIDR2", 0xFE8, "read_only", 0x3B, FULL),
    ("DWT", "PIDR3", 0xFEC, "read_only", 0x0, FULL),
    ("DWT", "CIDR0", 0xFF0, "read_only", 0xD, 0xFFFFFFFF),
    ("DWT", "CIDR1", 0xFF4, "read_only", 0xE0, 0xFFFFFFFF),
    ("DWT", "CIDR2", 0xFF8, "read_only", 0x5, 0xFFFFFFFF),
    ("DWT", "CIDR3", 0xFFC, "read_only", 0xB1, 0xFFFFFFFF),
    ("TPIU", "SSPSR", 0x0, "read_only", 0x0, 0x0),
    ("TPIU", "CSPSR", 0x4, "read_write", 0x1, 0xFFFFFFFF),
    ("TPIU", "ACPR", 0x10, "read_write", 0x0, 0xFFFFFFFF),
    ("TPIU", "SPPR", 0xF0, "read_write", 0x1, 0xFFFFFFFF),
    ("TPIU", "FFSR", 0x300, "read_only", 0x8, 0xFFFFFFFF),
    ("TPIU", "FFCR", 0x304, "read_write", 0x102, 0xFFFFFFFF),
    ("TPIU", "FSCR", 0x308, "read_only", 0x0, 0x0),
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
    ("TPIU", "DEVID", 0xFC8, "read_only", 0xCA1, FULL),
    ("TPIU", "DEVTYPE", 0xFCC, "read_only", 0x11, FULL),
    ("TPIU", "PIDR4", 0xFD0, "read_only", 0x4, 0xFFFFFFFF),
    ("TPIU", "PIDR5", 0xFD4, "read_only", 0x0, 0xFFFFFFFF),
    ("TPIU", "PIDR6", 0xFD8, "read_only", 0x0, 0xFFFFFFFF),
    ("TPIU", "PIDR7", 0xFDC, "read_only", 0x0, 0xFFFFFFFF),
    ("TPIU", "PIDR0", 0xFE0, "read_only", 0xA1, 0xFFFFFFFF),
    ("TPIU", "PIDR1", 0xFE4, "read_only", 0xB9, 0xFFFFFFFF),
    ("TPIU", "PIDR2", 0xFE8, "read_only", 0xB, FULL),
    ("TPIU", "PIDR3", 0xFEC, "read_only", 0x0, FULL),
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
    ("ITM", "TCR", "TSPRESCALE", 8, 2, "read_write"),
    ("ITM", "TCR", "GTSFREQ", 10, 2, "read_write"),
    ("ITM", "TCR", "TRACEBUSID", 16, 7, "read_write"),
    ("ITM", "TCR", "BUSY", 23, 1, "read_only"),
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
    ("DWT", "COMP0", "COMP", 0, 32, "read_write"),
    ("DWT", "MASK0", "MASK", 0, 5, "read_write"),
    ("DWT", "FUNCTION0", "FUNCTION", 0, 4, "read_write"),
    ("DWT", "FUNCTION0", "EMITRANGE", 5, 1, "read_write"),
    ("DWT", "FUNCTION0", "CYCMATCH", 7, 1, "read_write"),
    ("DWT", "FUNCTION0", "DATAVMATCH", 8, 1, "read_write"),
    ("DWT", "FUNCTION0", "LNK1ENA", 9, 1, "read_only"),
    ("DWT", "FUNCTION0", "DATAVSIZE", 10, 2, "read_write"),
    ("DWT", "FUNCTION0", "DATAVADDR0", 12, 4, "read_write"),
    ("DWT", "FUNCTION0", "DATAVADDR1", 16, 4, "read_write"),
    ("DWT", "FUNCTION0", "MATCHED", 24, 1, "read_only"),
    ("DWT", "COMP1", "COMP", 0, 32, "read_write"),
    ("DWT", "MASK1", "MASK", 0, 5, "read_write"),
    ("DWT", "FUNCTION1", "FUNCTION", 0, 4, "read_write"),
    ("DWT", "FUNCTION1", "EMITRANGE", 5, 1, "read_write"),
    ("DWT", "FUNCTION1", "DATAVMATCH", 8, 1, "read_write"),
    ("DWT", "FUNCTION1", "LNK1ENA", 9, 1, "read_only"),
    ("DWT", "FUNCTION1", "DATAVSIZE", 10, 2, "read_write"),
    ("DWT", "FUNCTION1", "DATAVADDR0", 12, 4, "read_write"),
    ("DWT", "FUNCTION1", "DATAVADDR1", 16, 4, "read_write"),
    ("DWT", "FUNCTION1", "MATCHED", 24, 1, "read_only"),
    ("DWT", "COMP2", "COMP", 0, 32, "read_write"),
    ("DWT", "MASK2", "MASK", 0, 5, "read_write"),
    ("DWT", "FUNCTION2", "FUNCTION", 0, 4, "read_write"),
    ("DWT", "FUNCTION2", "EMITRANGE", 5, 1, "read_write"),
    ("DWT", "FUNCTION2", "DATAVMATCH", 8, 1, "read_write"),
    ("DWT", "FUNCTION2", "LNK1ENA", 9, 1, "read_only"),
    ("DWT", "FUNCTION2", "DATAVSIZE", 10, 2, "read_write"),
    ("DWT", "FUNCTION2", "DATAVADDR0", 12, 4, "read_write"),
    ("DWT", "FUNCTION2", "DATAVADDR1", 16, 4, "read_write"),
    ("DWT", "FUNCTION2", "MATCHED", 24, 1, "read_only"),
    ("DWT", "COMP3", "COMP", 0, 32, "read_write"),
    ("DWT", "MASK3", "MASK", 0, 5, "read_write"),
    ("DWT", "FUNCTION3", "FUNCTION", 0, 4, "read_write"),
    ("DWT", "FUNCTION3", "EMITRANGE", 5, 1, "read_write"),
    ("DWT", "FUNCTION3", "DATAVMATCH", 8, 1, "read_write"),
    ("DWT", "FUNCTION3", "LNK1ENA", 9, 1, "read_only"),
    ("DWT", "FUNCTION3", "DATAVSIZE", 10, 2, "read_write"),
    ("DWT", "FUNCTION3", "DATAVADDR0", 12, 4, "read_write"),
    ("DWT", "FUNCTION3", "DATAVADDR1", 16, 4, "read_write"),
    ("DWT", "FUNCTION3", "MATCHED", 24, 1, "read_only"),
    ("TPIU", "SSPSR", "SWIDTH", 0, 32, "read_only"),
    ("TPIU", "CSPSR", "CWIDTH", 0, 32, "read_write"),
    ("TPIU", "ACPR", "PRESCALER", 0, 13, "read_write"),
    ("TPIU", "SPPR", "TXMODE", 0, 2, "read_write"),
    ("TPIU", "FFSR", "FLINPROG", 0, 1, "read_only"),
    ("TPIU", "FFSR", "FTSTOPPED", 1, 1, "read_only"),
    ("TPIU", "FFSR", "TCPRESENT", 2, 1, "read_only"),
    ("TPIU", "FFSR", "FTNONSTOP", 3, 1, "read_only"),
    ("TPIU", "FFCR", "ENFCONT", 1, 1, "read_write"),
    ("TPIU", "FFCR", "TRIGIN", 8, 1, "read_only"),
    ("TPIU", "TRIGGER", "TRIGGER", 0, 1, "read_only"),
    ("TPIU", "ITFTTD0", "ETMDATA0", 0, 8, "read_only"),
    ("TPIU", "ITFTTD0", "ETMDATA1", 8, 8, "read_only"),
    ("TPIU", "ITFTTD0", "ETMDATA2", 16, 8, "read_only"),
    ("TPIU", "ITFTTD0", "ETMBYTECOUNT", 24, 2, "read_only"),
    ("TPIU", "ITFTTD0", "ETMATVALID", 26, 1, "read_only"),
    ("TPIU", "ITFTTD0", "ITMBYTECOUNT", 27, 2, "read_only"),
    ("TPIU", "ITFTTD0", "ITMATVALID", 29, 1, "read_only"),
    ("TPIU", "ITATBCTR2", "ATREADY", 0, 1, "read_write"),
    ("TPIU", "ITATBCTR0", "ATVALID", 0, 1, "read_only"),
    ("TPIU", "ITFTTD1", "ITMDATA0", 0, 8, "read_only"),
    ("TPIU", "ITFTTD1", "ITMDATA1", 8, 8, "read_only"),
    ("TPIU", "ITFTTD1", "ITMDATA2", 16, 8, "read_only"),
    ("TPIU", "ITFTTD1", "ETMBYTECOUNT", 24, 2, "read_only"),
    ("TPIU", "ITFTTD1", "ETMATVALID", 26, 1, "read_only"),
    ("TPIU", "ITFTTD1", "ITMBYTECOUNT", 27, 2, "read_only"),
    ("TPIU", "ITFTTD1", "ITMATVALID", 29, 1, "read_only"),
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
    assert len(TRACE_REGISTERS) == 112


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


def test_the_itm_has_thirty_two_stimulus_ports_and_one_trace_enable(source: str) -> None:
    names = [r["name"] for r in _core(source)["ITM"]["registers"]]
    assert [f"STIM{n}" for n in range(32)] == [n for n in names if n.startswith("STIM")]
    assert "TER" in names and "TER0" not in names and "TER1" not in names and "STIM32" not in names
    stim = [r for r in _core(source)["ITM"]["registers"] if r["name"].startswith("STIM")]
    assert [r["offset"] for r in stim] == list(range(0, 0x80, 4))
    assert _register(source, "ITM", "TER")["aliases"] == ["ITM_TER"]


def test_the_manual_spelling_of_the_registers_is_an_alias(source: str) -> None:
    assert _register(source, "DWT", "CTRL")["aliases"] == ["DWT_CTRL"]
    assert _register(source, "DWT", "FUNCTION3")["aliases"] == ["DWT_FUNCTION3"]
    assert _register(source, "TPIU", "FFCR")["aliases"] == ["TPIU_FFCR"]
    assert _register(source, "TPIU", "DEVID")["aliases"] == ["TPIU_DEVID", "TPIU_TYPE"]
    assert _register(source, "TPIU", "PIDR0")["aliases"] == ["PID0"]
    assert _register(source, "TPIU", "TRIGGER").get("aliases") is None
    assert _register(source, "SYST", "STCR")["aliases"] == ["SYST_CALIB"]
    assert _register(source, "NVIC", "ISER0")["aliases"] == ["NVIC_ISER0"]
    assert _register(source, "MPU", "TYPE")["aliases"] == ["MPU_TYPE"]


def test_the_software_locks_are_write_only_words_at_0xfb0(source: str) -> None:
    for peripheral in ("ITM", "TPIU"):
        lar = _register(source, peripheral, "LAR")
        assert (lar["offset"], lar["acc"], lar["width"]) == (0xFB0, "write_only", 32)
        assert _register(source, peripheral, "LSR")["offset"] == 0xFB4
    assert "LAR" not in {r["name"] for r in _core(source)["DWT"]["registers"]}


def test_the_tpiu_device_type_is_a_trace_sink_at_0xfcc(source: str) -> None:
    devtype = _register(source, "TPIU", "DEVTYPE")
    assert (devtype["offset"], devtype["reset"], devtype["acc"]) == (0xFCC, 0x11, "read_only")
    assert devtype["aliases"] == ["TPIU_DEVTYPE"]


def test_the_software_locks_and_the_device_id_are_marked_inferred_and_nothing_else_is() -> None:
    root = ET.fromstring(TRACE_SVD.read_bytes())
    texts = {
        (p.findtext("name"), r.findtext("name")): r.findtext("description") or ""
        for p in root.iter("peripheral")
        for r in p.iter("register")
    }
    inferred = {key for key, text in texts.items() if "inferred" in text}
    assert inferred == {
        ("ITM", "LAR"),
        ("ITM", "LSR"),
        ("TPIU", "LAR"),
        ("TPIU", "LSR"),
        ("TPIU", "DEVID"),
    }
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
        0xFB0,
        0xFB4,
        *range(0xFD0, 0x1000, 4),
    ]
    assert set(reachable) == set(itm)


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
    assert {dwt[0x24 + 0x10 * n] for n in range(4)} == {f"MASK{n}" for n in range(4)}
    assert dwt[0x000] == "CTRL" and dwt[0x004] == "CYCCNT"
    assert _field(_register(source, "DWT", "CTRL"), "NUMCOMP")["lsb"] == 28


@pytest.mark.parametrize("name", PARTS)
def test_the_registers_the_core_serves_match_the_described_tpiu(name: str) -> None:
    """Under strict_peripherals every word of the TPIU window a host read does not refuse lies on
    a described register and reads its described reset under the register's mask, the ID rows
    are those of 100166 Table 11-1 and the described registers
    the model does not serve are exactly the unserved ones."""
    m = popcorn.Machine(mcu(name), image=popcorn.Image.elf(SMOKE), strict_peripherals=True)
    m.reset()
    m.mem.u32[DEMCR] = TRCENA
    described = {r["offset"]: r for r in _core(name)["TPIU"]["registers"]}
    served: dict[int, int] = {}
    for offset in range(0, 0x1000, 4):
        try:
            served[offset] = m.mem.u32[TPIU + offset]
        except popcorn.ModelError:
            continue
    assert served
    assert set(served) <= set(described)
    assert {r["name"] for o, r in described.items() if o not in served} == UNSERVED
    for offset, value in served.items():
        register = described[offset]
        mask = register["reset_mask"]
        assert value & mask == register["reset"] & mask, register["name"]
    assert (served[0xFE0], served[0xFE4]) == (0xA1, 0xB9)
    assert (served[0xFC8], served[0xFCC]) == (0xCA1, 0x11)
