"""`reset_mask` of a `[[resets]]` and a `[[registers]]` rule, and the vendor patches' full mask."""

import copy
from pathlib import Path

import pytest
from popcorn.stm32.description import _sources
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
from popcorn.stm32.description._patches import PatchTarget, apply_patches, load_patches, read_patch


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
    register = RegisterDesc(
        name="CTRL",
        offset=0,
        width=8,
        reset=0,
        reset_mask=0,
        acc=Access.READ_WRITE,
        fields=[
            FieldDesc(
                name="V",
                lsb=0,
                width=8,
                acc=Access.READ_WRITE,
                on_write=WriteEffect.MODIFY,
                on_read=ReadEffect.NONE,
            )
        ],
    )
    peripheral = PeripheralDesc(
        name="DEV",
        ip="DEV",
        ip_version="",
        base=0x1000,
        size=0x100,
        registers=[register],
        cross_rules=[],
        irqs=[],
    )
    return PatchTarget(peripherals=[peripheral], irqs=[], core=_core())


def _apply(tmp_path: Path, body: str) -> PatchTarget:
    path = tmp_path / "p.toml"
    path.write_text(f'format = 1\n[match]\nparts = ["P*"]\n{body}', encoding="utf-8")
    target = _target()
    apply_patches(load_patches([path], part="P1", svd_name="p.svd"), target)
    return target


def _register(target: PatchTarget, name: str = "CTRL") -> RegisterDesc:
    return next(r for r in target.peripherals[0].registers if r.name == name)


_RESET = """
[[resets]]
peripheral = "DEV"
register = "CTRL"
reset = {reset}
source = "test"
{mask}
"""

_ADD = """
[[registers]]
peripheral = "DEV"
name = "NEW"
offset = 4
width = 8
reset = {reset}
acc = "read_write"
fields = [{{ name = "V", lsb = 0, width = 8 }}]
source = "test"
{mask}
"""


def test_a_reset_rule_without_a_mask_writes_the_full_register_mask(tmp_path: Path) -> None:
    target = _apply(tmp_path, _RESET.format(reset="0x12", mask=""))
    assert (_register(target).reset, _register(target).reset_mask) == (0x12, 0xFF)


def test_a_reset_rule_with_a_mask_writes_that_mask(tmp_path: Path) -> None:
    target = _apply(tmp_path, _RESET.format(reset="0x50", mask="reset_mask = 0xF0"))
    assert (_register(target).reset, _register(target).reset_mask) == (0x50, 0xF0)


def test_a_reset_rule_with_mask_zero_leaves_every_bit_unknown(tmp_path: Path) -> None:
    target = _apply(tmp_path, _RESET.format(reset="0", mask="reset_mask = 0"))
    assert _register(target).reset_mask == 0


@pytest.mark.parametrize(
    ("reset", "mask", "key"),
    [
        ("0x01", "reset_mask = 0xF0", "resets[0].reset"),
        ("0x00", "reset_mask = 0x1F0", "resets[0].reset_mask"),
    ],
    ids=["bit-outside-mask", "mask-wider-than-register"],
)
def test_a_reset_rule_is_refused_for_a_bit_outside_the_mask_or_a_mask_past_the_width(
    tmp_path: Path, reset: str, mask: str, key: str
) -> None:
    with pytest.raises(DescriptionError) as excinfo:
        _apply(tmp_path, _RESET.format(reset=reset, mask=mask))
    assert excinfo.value.key == key


def test_an_added_register_has_the_full_mask_without_reset_mask_and_that_mask_with_it(
    tmp_path: Path,
) -> None:
    full = _apply(tmp_path, _ADD.format(reset="0x34", mask=""))
    assert (_register(full, "NEW").reset, _register(full, "NEW").reset_mask) == (0x34, 0xFF)
    unknown = _apply(tmp_path, _ADD.format(reset="0", mask="reset_mask = 0"))
    assert (_register(unknown, "NEW").reset, _register(unknown, "NEW").reset_mask) == (0, 0)
    partial = _apply(tmp_path, _ADD.format(reset="0x30", mask="reset_mask = 0xF0"))
    assert _register(partial, "NEW").reset_mask == 0xF0


@pytest.mark.parametrize(
    ("reset", "mask", "key"),
    [
        ("0x01", "reset_mask = 0xF0", "registers[0].reset"),
        ("0x00", "reset_mask = 0x1F0", "registers[0].reset_mask"),
    ],
    ids=["bit-outside-mask", "mask-wider-than-register"],
)
def test_an_added_register_is_refused_for_a_bit_outside_the_mask_or_a_mask_past_the_width(
    tmp_path: Path, reset: str, mask: str, key: str
) -> None:
    with pytest.raises(DescriptionError) as excinfo:
        _apply(tmp_path, _ADD.format(reset=reset, mask=mask))
    assert excinfo.value.key == key


_RESETS = """
[[resets]]
peripheral = "DEV"
{which}
reset = 0x12
source = "test"
"""


def _second(target: PatchTarget) -> RegisterDesc:
    register = copy.deepcopy(target.peripherals[0].registers[0])
    register.name = "OTHER"
    register.offset = 4
    target.peripherals[0].registers.append(register)
    return register


def test_a_reset_rule_with_a_list_sets_every_register_of_it(tmp_path: Path) -> None:
    path = tmp_path / "p.toml"
    path.write_text(
        'format = 1\n[match]\nparts = ["P*"]\n'
        + _RESETS.format(which='registers = ["CTRL", "OTHER"]'),
        encoding="utf-8",
    )
    target = _target()
    _second(target)
    apply_patches(load_patches([path], part="P1", svd_name="p.svd"), target)
    assert [(r.reset, r.reset_mask) for r in target.peripherals[0].registers] == [(0x12, 0xFF)] * 2


@pytest.mark.parametrize(
    ("which", "key"),
    [
        ('register = "CTRL"\nregisters = ["OTHER"]', "resets[0]"),
        ("", "resets[0]"),
        ("registers = []", "resets[0].registers"),
        ('registers = ["CTRL", "CTRL"]', "resets[0].register"),
        ('registers = ["NOSUCH"]', "resets[0].register"),
    ],
    ids=["both", "neither", "empty", "twice", "unknown"],
)
def test_a_reset_rule_names_its_registers_by_exactly_one_form(
    tmp_path: Path, which: str, key: str
) -> None:
    path = tmp_path / "p.toml"
    path.write_text(
        'format = 1\n[match]\nparts = ["P*"]\n' + _RESETS.format(which=which), encoding="utf-8"
    )
    target = _target()
    _second(target)
    with pytest.raises(DescriptionError) as excinfo:
        apply_patches(load_patches([path], part="P1", svd_name="p.svd"), target)
    assert excinfo.value.key == key


def test_no_vendor_patch_sets_a_reset_mask() -> None:
    files = sorted(Path(_sources.__file__).parent.joinpath("patches").glob("*.toml"))
    assert files
    for path in files:
        patch = read_patch(path)
        assert all(rule.reset_mask is None for rule in patch.resets or []), path.name
        assert all(rule.reset_mask is None for rule in patch.registers or []), path.name
