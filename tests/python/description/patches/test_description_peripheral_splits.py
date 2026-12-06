"""`[[peripheral_splits]]`: one SVD peripheral cut into parts by absolute register address."""

import copy
from pathlib import Path

import pytest
from popcorn.stm32.description._errors import DescriptionError
from popcorn.stm32.description._model import (
    Access,
    CoreDesc,
    CrossEffect,
    CrossRule,
    FieldDesc,
    PeripheralDesc,
    PeripheralIrq,
    ReadEffect,
    RegisterDesc,
    WriteEffect,
)
from popcorn.stm32.description._patches import PatchReport, PatchTarget, apply_patches, load_patches


def _register(name: str, offset: int, width: int = 32) -> RegisterDesc:
    return RegisterDesc(
        name=name,
        offset=offset,
        width=width,
        reset=0,
        reset_mask=0,
        acc=Access.READ_WRITE,
        fields=[
            FieldDesc(
                name="V",
                lsb=0,
                width=width,
                acc=Access.READ_WRITE,
                on_write=WriteEffect.MODIFY,
                on_read=ReadEffect.NONE,
            )
        ],
    )


def _peripheral(name: str, base: int, size: int, registers: list[RegisterDesc]) -> PeripheralDesc:
    return PeripheralDesc(
        name=name,
        ip=name,
        ip_version="",
        base=base,
        size=size,
        registers=registers,
        cross_rules=[],
        irqs=[],
    )


def _core() -> CoreDesc:
    return CoreDesc(
        cpu="CM33",
        revision="",
        fpu=False,
        fpu_double=False,
        mpu=False,
        mpu_regions=0,
        mpu_regions_secure=0,
        sau_regions=0,
        trustzone=False,
        dsp=False,
        nvic_prio_bits=0,
        num_irqs=0,
        vendor_systick_config=False,
        reset_clock_hz=0,
    )


def _target() -> PatchTarget:
    nvic = _peripheral(
        "NVIC",
        0xE000_E004,
        0x1000,
        [_register("ICTR", 0x0), _register("ISER0", 0xFC), _register("ICER0", 0x17C)],
    )
    nvic.irqs = [PeripheralIrq(number=1, name="IRQ")]
    sig = _peripheral("SIG", 0xE000_EF00, 0x20, [_register("STIR", 0x0)])
    return PatchTarget(peripherals=[nvic, sig], irqs=[], core=_core())


_SPLIT = """
[[peripheral_splits]]
peripheral = "NVIC"
source = "DDI0553B D1.1 Table D1-1"
{extra}
[[peripheral_splits.parts]]
name = "ICB"
base = 0xE000E000
size = 0x60
[[peripheral_splits.parts]]
name = "NVIC"
base = 0xE000E100
size = 0x400
"""


def _write(tmp_path: Path, body: str, name: str = "core.toml") -> Path:
    path = tmp_path / name
    path.write_text(f'format = 1\n[match]\nparts = ["CM33"]\n{body}', encoding="utf-8")
    return path


def _apply(target: PatchTarget, *paths: Path) -> PatchReport:
    return apply_patches(load_patches(list(paths), part="CM33", svd_name="core.svd"), target)


def _split(extra: str = "drop_rest = true") -> str:
    return _SPLIT.format(extra=extra)


def _refused(tmp_path: Path, body: str, target: PatchTarget | None = None) -> DescriptionError:
    target = target or _target()
    before = copy.deepcopy(target.peripherals)
    with pytest.raises(DescriptionError) as excinfo:
        _apply(target, _write(tmp_path, body))
    assert target.peripherals == before
    return excinfo.value


def test_a_split_assigns_registers_by_absolute_address_and_rebases_offsets(
    tmp_path: Path,
) -> None:
    target = _target()
    report = _apply(target, _write(tmp_path, _split()))
    by_name = {p.name: p for p in target.peripherals}
    assert [p.name for p in target.peripherals] == ["ICB", "NVIC", "SIG"]
    assert (by_name["NVIC"].base, by_name["NVIC"].size) == (0xE000_E100, 0x400)
    assert [(r.name, r.offset) for r in by_name["NVIC"].registers] == [
        ("ISER0", 0x0),
        ("ICER0", 0x80),
    ]
    assert [(r.name, r.offset) for r in by_name["ICB"].registers] == [("ICTR", 0x4)]
    assert report.peripherals_split == 1


def test_the_part_named_like_the_source_keeps_its_irqs_and_the_others_get_none(
    tmp_path: Path,
) -> None:
    target = _target()
    _apply(target, _write(tmp_path, _split()))
    by_name = {p.name: p for p in target.peripherals}
    assert [(i.number, i.name) for i in by_name["NVIC"].irqs] == [(1, "IRQ")]
    assert by_name["ICB"].irqs == []
    assert (by_name["ICB"].ip, by_name["NVIC"].ip) == ("ICB", "NVIC")


def test_a_register_in_no_part_is_refused_unless_drop_rest_is_set(tmp_path: Path) -> None:
    target = _target()
    target.peripherals[0].registers.append(_register("FAR", 0x800))
    error = _refused(tmp_path, _split(extra=""), target)
    assert error.key == "peripheral_splits[0].peripheral"
    assert "FAR at 0xe000e804" in error.expected
    kept = _target()
    kept.peripherals[0].registers.append(_register("FAR", 0x800))
    _apply(kept, _write(tmp_path, _split(), "kept.toml"))
    names = [r.name for p in kept.peripherals for r in p.registers]
    assert "FAR" not in names


def test_overlapping_parts_a_duplicate_name_and_a_taken_name_are_refused(
    tmp_path: Path,
) -> None:
    overlap = _SPLIT.format(extra="drop_rest = true").replace("0xE000E100", "0xE000E040")
    assert _refused(tmp_path, overlap).key == "peripheral_splits[0].parts[1].base"
    twice = _SPLIT.format(extra="drop_rest = true").replace('"ICB"', '"NVIC"')
    assert _refused(tmp_path, twice).key == "peripheral_splits[0].parts[1].name"
    taken = _SPLIT.format(extra="drop_rest = true").replace('"ICB"', '"SIG"')
    assert _refused(tmp_path, taken).key == "peripheral_splits[0].parts[0].name"


def test_a_register_across_the_edge_of_a_part_is_refused(tmp_path: Path) -> None:
    target = _target()
    target.peripherals[0].registers.append(_register("EDGE", 0x5A))
    error = _refused(tmp_path, _split(), target)
    assert error.key == "peripheral_splits[0].parts"
    assert "EDGE at 0xe000e05e" in error.expected


def test_an_alternate_link_across_two_parts_is_refused(tmp_path: Path) -> None:
    target = _target()
    target.peripherals[0].registers[1].alternate_of = "ICTR"
    error = _refused(tmp_path, _split(), target)
    assert error.key == "peripheral_splits[0].parts"
    assert error.expected == "ISER0 in the part of ICTR"


def test_a_link_to_a_dropped_register_is_refused(tmp_path: Path) -> None:
    target = _target()
    target.peripherals[0].registers.append(_register("FAR", 0x800))
    target.peripherals[0].registers[1].alternate_of = "FAR"
    assert _refused(tmp_path, _split(), target).expected == "ISER0 in the part of FAR"


def test_an_alternate_link_inside_one_part_is_kept(tmp_path: Path) -> None:
    target = _target()
    target.peripherals[0].registers[2].alternate_of = "ISER0"
    _apply(target, _write(tmp_path, _split()))
    nvic = next(p for p in target.peripherals if p.name == "NVIC")
    assert [(r.name, r.alternate_of) for r in nvic.registers] == [
        ("ISER0", None),
        ("ICER0", "ISER0"),
    ]


def test_an_unknown_an_aliased_and_a_partless_split_are_refused(tmp_path: Path) -> None:
    unknown = _split().replace('peripheral = "NVIC"', 'peripheral = "NOSUCH"')
    assert _refused(tmp_path, unknown).key == "peripheral_splits[0].peripheral"
    aliased = _target()
    aliased.peripherals[1].alias_of = "NVIC"
    assert _refused(tmp_path, _split(), aliased).expected == "a peripheral with no alias"
    missing = 'peripheral = "NVIC"\nsource = "x"'
    with pytest.raises(DescriptionError) as excinfo:
        _apply(_target(), _write(tmp_path, f"[[peripheral_splits]]\n{missing}"))
    assert excinfo.value.key == "peripheral_splits[0].parts"
    assert excinfo.value.expected == "required"


def test_a_split_with_no_part_is_refused_and_leaves_the_peripheral(tmp_path: Path) -> None:
    body = (
        '[[peripheral_splits]]\nperipheral = "NVIC"\nsource = "x"\nparts = []\ndrop_rest = true\n'
    )
    error = _refused(tmp_path, body)
    assert (error.key, error.expected) == ("peripheral_splits[0].parts", "at least one part")


def test_a_split_of_a_peripheral_with_cross_rules_is_refused(tmp_path: Path) -> None:
    target = _target()
    target.peripherals[0].cross_rules = [
        CrossRule(
            reg="ICTR", field="V", target_reg="ISER0", target_field="V", effect=CrossEffect.SET
        )
    ]
    error = _refused(tmp_path, _split(), target)
    assert (error.key, error.expected) == (
        "peripheral_splits[0].peripheral",
        "a peripheral with no cross rules",
    )


def test_a_split_that_gives_no_part_the_name_of_a_peripheral_with_irqs_is_refused(
    tmp_path: Path,
) -> None:
    renamed = _split().replace('name = "NVIC"', 'name = "NVIC2"')
    error = _refused(tmp_path, renamed)
    assert error.key == "peripheral_splits[0].parts"
    assert error.expected == "a part named NVIC, which keeps its IRQs"
    target = _target()
    target.peripherals[0].irqs = []
    _apply(target, _write(tmp_path, renamed, "free.toml"))
    assert [p.name for p in target.peripherals] == ["ICB", "NVIC2", "SIG"]


def test_a_merge_after_a_split_folds_a_peripheral_into_a_part(tmp_path: Path) -> None:
    merge = """
[[peripheral_merges]]
into = "NVIC"
peripherals = ["SIG"]
size = 0x1000
source = "DDI0553B D1.2 STIR"
"""
    target = _target()
    report = _apply(target, _write(tmp_path, _split() + merge))
    nvic = next(p for p in target.peripherals if p.name == "NVIC")
    assert [(r.name, r.offset) for r in nvic.registers] == [
        ("ISER0", 0x0),
        ("ICER0", 0x80),
        ("STIR", 0xE00),
    ]
    assert [p.name for p in target.peripherals] == ["ICB", "NVIC"]
    assert (report.peripherals_split, report.peripherals_merged) == (1, 1)
