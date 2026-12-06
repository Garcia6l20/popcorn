"""The `core_peripherals` golden table: CP, CR and CF lines, apart from the vendor tables."""

from dataclasses import replace
from pathlib import Path

from popcorn.stm32.description._binder import load_json
from popcorn.stm32.description._golden import canonical_dumps, compute_counts
from popcorn.stm32.description._model import (
    Access,
    FieldDesc,
    PartDescription,
    PeripheralDesc,
    ReadEffect,
    RegisterDesc,
    WriteEffect,
)
from popcorn.stm32.description._patches import PatchReport

M33_JSON = Path(__file__).parents[4] / "tests" / "data" / "core" / "m33.json"


def _description() -> PartDescription:
    return load_json(M33_JSON.read_text(encoding="utf-8"), file=str(M33_JSON))


def _nvic() -> PeripheralDesc:
    fields = [
        FieldDesc(
            name=name,
            lsb=lsb,
            width=16,
            acc=Access.READ_WRITE,
            on_write=WriteEffect.MODIFY,
            on_read=ReadEffect.NONE,
        )
        for name, lsb in (("SETENA", 0), ("HI", 16))
    ]
    register = RegisterDesc(
        name="ISER0",
        offset=0,
        width=32,
        reset=0,
        reset_mask=0,
        acc=Access.READ_WRITE,
        fields=fields,
        aliases=["NVIC_ISER0"],
    )
    return PeripheralDesc(
        name="NVIC",
        ip="NVIC",
        ip_version="",
        base=0xE000E100,
        size=0x400,
        registers=[register],
        cross_rules=[],
        irqs=[],
    )


def test_an_empty_core_list_dumps_one_empty_line_and_counts_no_register() -> None:
    description = _description()
    assert canonical_dumps(description)["core_peripherals"] == "\n"
    assert compute_counts(description, PatchReport()).core_registers == 0


def test_a_core_list_dumps_cp_cr_and_cf_lines_and_counts_its_registers() -> None:
    description = replace(_description(), core_peripherals=[_nvic()])
    assert canonical_dumps(description)["core_peripherals"].splitlines() == [
        "CP NVIC 0xe000e100 0x00000400 NVIC - -",
        "CR NVIC ISER0 0x0000 32 read_write 0x00000000 0x00000000 2 - NVIC_ISER0",
        "CF NVIC ISER0 SETENA 0 16 read_write modify none",
        "CF NVIC ISER0 HI 16 16 read_write modify none",
    ]
    assert compute_counts(description, PatchReport()).core_registers == 1


def test_the_core_list_moves_no_vendor_table() -> None:
    plain = canonical_dumps(_description())
    listed = canonical_dumps(replace(_description(), core_peripherals=[_nvic()]))
    assert {name for name in plain if plain[name] != listed[name]} == {"core_peripherals"}
