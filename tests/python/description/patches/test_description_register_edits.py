"""`[[register_edits]]`: width, access and `alternate_of` of a register already in the list."""

import copy
from pathlib import Path

import pytest
from popcorn.stm32.description._errors import DescriptionError
from popcorn.stm32.description._model import (
    Access,
    CoreDesc,
    FieldDesc,
    PeripheralDesc,
    ReadEffect,
    RegisterDesc,
    WriteEffect,
)
from popcorn.stm32.description._patches import PatchReport, PatchTarget, apply_patches, load_patches


def _register(name: str, offset: int, width: int, acc: Access, lsb_width: int) -> RegisterDesc:
    return RegisterDesc(
        name=name,
        offset=offset,
        width=width,
        reset=0,
        reset_mask=0,
        acc=acc,
        fields=[
            FieldDesc(
                name="V",
                lsb=0,
                width=lsb_width,
                acc=acc,
                on_write=WriteEffect.MODIFY,
                on_read=ReadEffect.NONE,
            )
        ],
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
    registers = [
        _register("CFSR", 0x28, 32, Access.READ_WRITE, 32),
        _register("UFSR", 0x2A, 32, Access.READ_WRITE, 10),
        _register("RO", 0x30, 32, Access.READ_ONLY, 8),
    ]
    peripheral = PeripheralDesc(
        name="SCB",
        ip="SCB",
        ip_version="",
        base=0xE000ED00,
        size=0x100,
        registers=registers,
        cross_rules=[],
        irqs=[],
    )
    alias = copy.deepcopy(peripheral)
    alias.name = "SEC_SCB"
    alias.alias_of = "SCB"
    return PatchTarget(peripherals=[peripheral, alias], irqs=[], core=_core())


def _apply(tmp_path: Path, body: str, target: PatchTarget | None = None) -> PatchReport:
    path = tmp_path / "e.toml"
    path.write_text(f'format = 1\n[match]\nparts = ["E*"]\n{body}', encoding="utf-8")
    target = target or _target()
    return apply_patches(load_patches([path], part="E1", svd_name="e.svd"), target)


def _edit(register: str, *lines: str) -> str:
    rows = "\n".join(lines)
    return (
        f'[[register_edits]]\nperipheral = "SCB"\nregister = "{register}"\nsource = "x"\n{rows}\n'
    )


def _refused(tmp_path: Path, body: str) -> DescriptionError:
    target = _target()
    before = copy.deepcopy(target.peripherals)
    with pytest.raises(DescriptionError) as excinfo:
        _apply(tmp_path, body, target)
    assert target.peripherals == before
    return excinfo.value


def test_a_width_and_a_link_change_the_register_and_its_alias(tmp_path: Path) -> None:
    target = _target()
    report = _apply(tmp_path, _edit("UFSR", "width = 16", 'alternate_of = "CFSR"'), target)
    for peripheral in target.peripherals:
        ufsr = next(r for r in peripheral.registers if r.name == "UFSR")
        assert (ufsr.width, ufsr.alternate_of) == (16, "CFSR")
    assert report.registers_edited == 1


def test_an_access_edit_sets_the_register_and_every_field(tmp_path: Path) -> None:
    target = _target()
    _apply(tmp_path, _edit("RO", 'acc = "read_write"'), target)
    register = next(r for r in target.peripherals[0].registers if r.name == "RO")
    assert register.acc is Access.READ_WRITE
    assert [f.acc for f in register.fields] == [Access.READ_WRITE]


def test_an_edit_with_nothing_to_set_is_refused(tmp_path: Path) -> None:
    error = _refused(tmp_path, _edit("UFSR"))
    assert (error.key, error.expected) == (
        "register_edits[0]",
        "an acc, a width or an alternate_of",
    )


def test_a_width_that_cuts_a_field_is_refused(tmp_path: Path) -> None:
    error = _refused(tmp_path, _edit("UFSR", "width = 8"))
    assert (error.key, error.expected) == (
        "register_edits[0].width",
        "a width holding the field V",
    )


def test_a_width_the_offset_is_not_aligned_to_is_refused(tmp_path: Path) -> None:
    assert _refused(tmp_path, _edit("UFSR", "width = 32")).key == "register_edits[0].width"


def test_a_width_other_than_8_16_or_32_is_refused(tmp_path: Path) -> None:
    with pytest.raises(DescriptionError):
        _apply(tmp_path, _edit("UFSR", "width = 24"))


def test_a_link_to_itself_or_an_unknown_register_is_refused(tmp_path: Path) -> None:
    for name in ("UFSR", "NOSUCH"):
        error = _refused(tmp_path, _edit("UFSR", f'alternate_of = "{name}"'))
        assert error.key == "register_edits[0].alternate_of"


def test_a_link_on_a_register_not_aligned_to_its_width_is_kept(tmp_path: Path) -> None:
    target = _target()
    _apply(tmp_path, _edit("UFSR", 'alternate_of = "CFSR"'), target)
    ufsr = next(r for r in target.peripherals[0].registers if r.name == "UFSR")
    assert (ufsr.width, ufsr.alternate_of) == (32, "CFSR")


def test_an_unknown_register_is_refused(tmp_path: Path) -> None:
    assert _refused(tmp_path, _edit("NOSUCH", 'acc = "read_write"')).key == (
        "register_edits[0].register"
    )
