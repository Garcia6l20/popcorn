import copy
from pathlib import Path

import pytest
from popcorn.stm32.description._cubemx import DbIp, DbPart, read_part, read_rzone
from popcorn.stm32.description._errors import DescriptionError
from popcorn.stm32.description._model import (
    Access,
    AlternateDesc,
    RegionAccess,
    RegionDesc,
    RegionKind,
    WriteEffect,
)
from popcorn.stm32.description._patches import (
    LoadedPatch,
    PatchReport,
    PatchTarget,
    apply_alternate_adds,
    apply_alternate_drops,
    apply_patches,
    is_smps_part,
    load_patches,
)
from popcorn.stm32.description._sources import Sources
from popcorn.stm32.description._svd import expand_svd

from ..conftest import target_from_svd, target_peripheral

SVD_DIR = Path(__file__).parents[4] / "tests" / "data" / "stm32" / "svd"
DB_DIR = Path(__file__).parents[4] / "tests" / "data" / "stm32" / "db"
PATCH_DIR = Path(__file__).parents[4] / "tests" / "data" / "stm32" / "patches"
STM32U5_TOML = (
    Path(__file__).parents[4]
    / "python"
    / "popcorn"
    / "stm32"
    / "description"
    / "patches"
    / "stm32u5.toml"
)


def _synthetic_target() -> PatchTarget:
    device = expand_svd((SVD_DIR / "synthetic.svd").read_bytes(), file="synthetic.svd")
    return target_from_svd(device)


def _write_patch(tmp_path: Path, text: str, name: str = "patch.toml") -> Path:
    path = tmp_path / name
    path.write_text(text, encoding="utf-8")
    return path


def test_load_patches_filters_by_match() -> None:
    patches = load_patches([PATCH_DIR / "good.toml"], part="TOY1", svd_name="synthetic.svd")
    assert len(patches) == 1
    assert patches[0].path == PATCH_DIR / "good.toml"
    assert patches[0].patch.source == "synthetic probe for the patch engine"

    none_match = load_patches([PATCH_DIR / "good.toml"], part="OTHER", svd_name="synthetic.svd")
    assert none_match == []


def test_apply_good_patch_touches_every_rule_kind() -> None:
    device = expand_svd((SVD_DIR / "synthetic.svd").read_bytes(), file="synthetic.svd")
    target = target_from_svd(device, {"IPX": DbIp(instance="IPX", name="TYPEX", version="v1")})
    patches = load_patches([PATCH_DIR / "good.toml"], part="TOY1", svd_name="synthetic.svd")
    report = apply_patches(patches, target)

    assert report.ip_renamed == 1
    assert report.aliased == 1
    assert report.fields_touched == 1 + 3
    assert report.cross_rules_added == 1
    assert report.irqs_dropped == 1
    assert report.irqs_added == 1
    assert report.core_fields_set == 1

    a = target_peripheral(target, "A")
    assert a.ip == "TYPEX"
    sr = next(r for r in a.registers if r.name == "SR")
    f_field = next(f for f in sr.fields if f.name == "F")
    assert f_field.on_write.value == "zero_to_clear"

    sec_d = target_peripheral(target, "SEC_D")
    d = target_peripheral(target, "D")
    assert sec_d.alias_of == "D"
    assert sec_d.ip == d.ip

    b = target_peripheral(target, "B")
    for name in ("ARR0", "ARR1", "ARR2"):
        register = next(r for r in b.registers if r.name == name)
        v_field = next(f for f in register.fields if f.name == "V")
        assert v_field.on_read.value == "set"

    assert len(a.cross_rules) == 1
    cross = a.cross_rules[0]
    assert cross.reg == "SR2"
    assert cross.field == "R"
    assert cross.target_reg == "SR"
    assert cross.target_field == "F"

    assert "A_IRQ" not in {irq.name for irq in target.irqs}
    assert 3 not in [line.number for line in a.irqs]
    assert any(irq.number == 5 and irq.name == "NEW_IRQ" for irq in target.irqs)
    assert 5 in [line.number for line in b.irqs]

    assert target.core.reset_clock_hz == 8_000_000


def test_each_range_low_greater_than_high_is_an_error(tmp_path: Path) -> None:
    text = """
    format = 1
    source = "probe"

    [match]
    parts = ["TOY*"]

    [[fields]]
    instances = ["B"]
    registers = ["ARR{n}"]
    fields = ["V"]
    on_read = "set"
    each = { n = [2, 0] }
    source = "probe"
    """
    path = _write_patch(tmp_path, text)
    target = _synthetic_target()
    patches = load_patches([path], part="TOY1", svd_name="synthetic.svd")
    with pytest.raises(DescriptionError) as excinfo:
        apply_patches(patches, target)
    assert excinfo.value.file == str(path)
    assert excinfo.value.key == "fields[0].each.n"


def test_unknown_instance_selector_is_an_error(tmp_path: Path) -> None:
    text = """
    format = 1
    [match]
    parts = ["TOY*"]
    [[fields]]
    instances = ["NOPE"]
    registers = ["SR"]
    fields = ["F"]
    on_write = "modify"
    source = "probe"
    """
    path = _write_patch(tmp_path, text)
    target = _synthetic_target()
    patches = load_patches([path], part="TOY1", svd_name="synthetic.svd")
    with pytest.raises(DescriptionError) as excinfo:
        apply_patches(patches, target)
    assert excinfo.value.file == str(path)
    assert excinfo.value.key == "fields[0].instances"


def test_unknown_register_is_an_error(tmp_path: Path) -> None:
    text = """
    format = 1
    [match]
    parts = ["TOY*"]
    [[fields]]
    instances = ["A"]
    registers = ["NOPE"]
    fields = ["F"]
    on_write = "modify"
    source = "probe"
    """
    path = _write_patch(tmp_path, text)
    target = _synthetic_target()
    patches = load_patches([path], part="TOY1", svd_name="synthetic.svd")
    with pytest.raises(DescriptionError) as excinfo:
        apply_patches(patches, target)
    assert excinfo.value.file == str(path)
    assert excinfo.value.key == "fields[0].registers"


def test_unknown_field_is_an_error(tmp_path: Path) -> None:
    text = """
    format = 1
    [match]
    parts = ["TOY*"]
    [[fields]]
    instances = ["A"]
    registers = ["SR"]
    fields = ["NOPE"]
    on_write = "modify"
    source = "probe"
    """
    path = _write_patch(tmp_path, text)
    target = _synthetic_target()
    patches = load_patches([path], part="TOY1", svd_name="synthetic.svd")
    with pytest.raises(DescriptionError) as excinfo:
        apply_patches(patches, target)
    assert excinfo.value.file == str(path)
    assert excinfo.value.key == "fields[0].fields"


def test_unknown_irq_in_drop_is_an_error(tmp_path: Path) -> None:
    text = """
    format = 1
    [match]
    parts = ["TOY*"]
    [irqs]
    drop = ["NOPE_IRQ"]
    """
    path = _write_patch(tmp_path, text)
    target = _synthetic_target()
    patches = load_patches([path], part="TOY1", svd_name="synthetic.svd")
    with pytest.raises(DescriptionError) as excinfo:
        apply_patches(patches, target)
    assert excinfo.value.file == str(path)
    assert excinfo.value.key == "irqs.drop.NOPE_IRQ"


def test_add_on_an_existing_irq_number_is_an_error(tmp_path: Path) -> None:
    text = """
    format = 1
    [match]
    parts = ["TOY*"]
    [irqs]
    add = [{ number = 3, name = "DUP", peripheral = "B" }]
    """
    path = _write_patch(tmp_path, text)
    target = _synthetic_target()
    patches = load_patches([path], part="TOY1", svd_name="synthetic.svd")
    with pytest.raises(DescriptionError) as excinfo:
        apply_patches(patches, target)
    assert excinfo.value.file == str(path)
    assert excinfo.value.key == "irqs.add.DUP"


def test_selector_with_both_ip_and_instances_is_an_error(tmp_path: Path) -> None:
    text = """
    format = 1
    [match]
    parts = ["TOY*"]
    [[fields]]
    ip = "A"
    instances = ["A"]
    registers = ["SR"]
    fields = ["F"]
    on_write = "modify"
    source = "probe"
    """
    path = _write_patch(tmp_path, text)
    with pytest.raises(DescriptionError) as excinfo:
        load_patches([path], part="TOY1", svd_name="synthetic.svd")
    assert excinfo.value.file == str(path)
    assert excinfo.value.key == "fields[0]"


def test_selector_matching_nothing_is_an_error(tmp_path: Path) -> None:
    text = """
    format = 1
    [match]
    parts = ["TOY*"]
    [[fields]]
    ip = "no_such_ip"
    registers = ["SR"]
    fields = ["F"]
    on_write = "modify"
    source = "probe"
    """
    path = _write_patch(tmp_path, text)
    target = _synthetic_target()
    patches = load_patches([path], part="TOY1", svd_name="synthetic.svd")
    with pytest.raises(DescriptionError) as excinfo:
        apply_patches(patches, target)
    assert excinfo.value.file == str(path)
    assert excinfo.value.key == "fields[0]"


def test_two_rules_setting_one_field_differently_is_an_error(tmp_path: Path) -> None:
    text = """
    format = 1
    [match]
    parts = ["TOY*"]
    [[fields]]
    instances = ["A"]
    registers = ["SR"]
    fields = ["F"]
    on_write = "modify"
    source = "probe"
    [[fields]]
    instances = ["A"]
    registers = ["SR"]
    fields = ["F"]
    on_write = "zero_to_clear"
    source = "probe"
    """
    path = _write_patch(tmp_path, text)
    target = _synthetic_target()
    patches = load_patches([path], part="TOY1", svd_name="synthetic.svd")
    with pytest.raises(DescriptionError) as excinfo:
        apply_patches(patches, target)
    assert excinfo.value.file == str(path)
    assert excinfo.value.key == "fields[1].on_write"


def _width_patch(tmp_path: Path, field: str, width: int, *, twice: bool = False) -> Path:
    rule = f"""
[[fields]]
instances = ["A"]
registers = ["SR"]
fields = ["{field}"]
width = {width}
source = "probe"
"""
    text = """
format = 1
[match]
parts = ["TOY*"]
""" + rule * (2 if twice else 1)
    return _write_patch(tmp_path, text)


def test_a_width_rule_widens_the_field_in_place(tmp_path: Path) -> None:
    target = _synthetic_target()
    path = _width_patch(tmp_path, "R", 3)
    report = apply_patches(load_patches([path], part="TOY1", svd_name="synthetic.svd"), target)
    sr = next(r for r in target_peripheral(target, "A").registers if r.name == "SR")
    assert [(f.name, f.lsb, f.width) for f in sr.fields] == [("F", 0, 1), ("R", 1, 3)]
    assert next(f for f in sr.fields if f.name == "R").on_read.value == "clear"
    assert report.fields_touched == 1


@pytest.mark.parametrize(
    ("field", "width", "twice", "reason"),
    [
        ("F", 2, False, "bits clear of the other fields"),
        ("R", 32, False, "bits inside the 32-bit register"),
        ("R", 2, True, "a field not already patched"),
    ],
)
def test_a_width_rule_refuses_an_overlap_an_overflow_or_a_second_width(
    tmp_path: Path, field: str, width: int, twice: bool, reason: str
) -> None:
    target = _synthetic_target()
    before = copy.deepcopy(target)
    path = _width_patch(tmp_path, field, width, twice=twice)
    patches = load_patches([path], part="TOY1", svd_name="synthetic.svd")
    with pytest.raises(DescriptionError) as excinfo:
        apply_patches(patches, target)
    assert excinfo.value.key == f"fields[{1 if twice else 0}].width"
    assert excinfo.value.expected == reason
    assert target == before


def test_alias_base_mismatch_is_an_error(tmp_path: Path) -> None:
    text = """
    format = 1
    [match]
    parts = ["TOY*"]
    [aliases]
    prefix = "SEC_"
    offset = 0x20000000
    """
    path = _write_patch(tmp_path, text)
    target = _synthetic_target()
    patches = load_patches([path], part="TOY1", svd_name="synthetic.svd")
    with pytest.raises(DescriptionError) as excinfo:
        apply_patches(patches, target)
    assert excinfo.value.file == str(path)
    assert excinfo.value.key == "aliases.SEC_D.base"


def test_alias_layout_mismatch_is_an_error(tmp_path: Path) -> None:
    text = """
    format = 1
    [match]
    parts = ["TOY*"]
    [aliases]
    prefix = "SEC_"
    offset = 0x10000000
    """
    path = _write_patch(tmp_path, text)
    target = _synthetic_target()
    sec_d = target_peripheral(target, "SEC_D")
    sec_d.registers = [*list(sec_d.registers), sec_d.registers[0]]

    patches = load_patches([path], part="TOY1", svd_name="synthetic.svd")
    with pytest.raises(DescriptionError) as excinfo:
        apply_patches(patches, target)
    assert excinfo.value.file == str(path)
    assert excinfo.value.key == "aliases.SEC_D.registers"


def test_missing_source_is_an_error(tmp_path: Path) -> None:
    text = """
    format = 1
    [match]
    parts = ["TOY*"]
    [[fields]]
    instances = ["A"]
    registers = ["SR"]
    fields = ["F"]
    on_write = "modify"
    """
    path = _write_patch(tmp_path, text)
    with pytest.raises(DescriptionError) as excinfo:
        load_patches([path], part="TOY1", svd_name="synthetic.svd")
    assert excinfo.value.file == str(path)
    assert excinfo.value.key == "fields[0].source"


def test_unknown_key_is_an_error(tmp_path: Path) -> None:
    text = """
    format = 1
    bogus = true
    [match]
    parts = ["TOY*"]
    """
    path = _write_patch(tmp_path, text)
    with pytest.raises(DescriptionError) as excinfo:
        load_patches([path], part="TOY1", svd_name="synthetic.svd")
    assert excinfo.value.file == str(path)
    assert excinfo.value.key == "bogus"


def test_wrong_format_is_an_error(tmp_path: Path) -> None:
    text = """
    format = 2
    [match]
    parts = ["TOY*"]
    """
    path = _write_patch(tmp_path, text)
    with pytest.raises(DescriptionError) as excinfo:
        load_patches([path], part="TOY1", svd_name="synthetic.svd")
    assert excinfo.value.file == str(path)
    assert excinfo.value.key == "format"


def test_no_partial_application_on_error(tmp_path: Path) -> None:
    text = """
    format = 1
    [match]
    parts = ["TOY*"]
    [[fields]]
    instances = ["A"]
    registers = ["SR"]
    fields = ["F"]
    on_write = "modify"
    source = "probe"
    [[fields]]
    instances = ["A"]
    registers = ["SR"]
    fields = ["NOPE"]
    on_write = "modify"
    source = "probe"
    """
    path = _write_patch(tmp_path, text)
    target = _synthetic_target()
    before = copy.deepcopy(target)
    patches = load_patches([path], part="TOY1", svd_name="synthetic.svd")
    with pytest.raises(DescriptionError):
        apply_patches(patches, target)
    assert target == before


def test_drop_removes_peripherals_before_every_other_rule(tmp_path: Path) -> None:
    text = """
    format = 1
    [match]
    parts = ["TOY*"]
    [peripherals]
    drop = ["C", "B"]
    source = "probe"
    """
    path = _write_patch(tmp_path, text)
    target = _synthetic_target()
    names = {p.name for p in target.peripherals}
    patches = load_patches([path], part="TOY1", svd_name="synthetic.svd")
    report = apply_patches(patches, target)
    assert report.peripherals_dropped == 2
    assert {p.name for p in target.peripherals} == names - {"B", "C"}


def test_unknown_peripheral_in_drop_is_an_error(tmp_path: Path) -> None:
    text = """
    format = 1
    [match]
    parts = ["TOY*"]
    [peripherals]
    drop = ["NOPE"]
    source = "probe"
    """
    path = _write_patch(tmp_path, text)
    target = _synthetic_target()
    patches = load_patches([path], part="TOY1", svd_name="synthetic.svd")
    with pytest.raises(DescriptionError) as excinfo:
        apply_patches(patches, target)
    assert excinfo.value.file == str(path)
    assert excinfo.value.key == "peripherals.drop.NOPE"


def test_a_name_dropped_twice_is_an_error(tmp_path: Path) -> None:
    text = """
    format = 1
    [match]
    parts = ["TOY*"]
    [peripherals]
    drop = ["A"]
    source = "probe"
    """
    first = _write_patch(tmp_path, text, "family.toml")
    second = _write_patch(tmp_path, text, "part.toml")
    target = _synthetic_target()
    before = copy.deepcopy(target)
    patches = load_patches([first, second], part="TOY1", svd_name="synthetic.svd")
    with pytest.raises(DescriptionError) as excinfo:
        apply_patches(patches, target)
    assert excinfo.value.file == str(second)
    assert excinfo.value.key == "peripherals.drop"
    assert excinfo.value.expected == "each name once"
    assert target == before


def test_a_peripheral_rename_lands_before_the_alias_rule(tmp_path: Path) -> None:
    text = """
    format = 1
    [match]
    parts = ["TOY*"]
    [peripherals]
    renames = { D = "E", SEC_D = "SEC_E" }
    source = "probe"
    [aliases]
    prefix = "SEC_"
    offset = 0x10000000
    """
    path = _write_patch(tmp_path, text)
    target = _synthetic_target()
    names = {p.name for p in target.peripherals}
    report = apply_patches(load_patches([path], part="TOY1", svd_name="synthetic.svd"), target)
    assert report.peripherals_renamed == 2
    assert report.aliased == 1
    assert {p.name for p in target.peripherals} == (names - {"D", "SEC_D"}) | {"E", "SEC_E"}
    assert target_peripheral(target, "SEC_E").alias_of == "E"


@pytest.mark.parametrize(
    ("section", "key", "expected"),
    [
        (
            'renames = { NOPE = "Z" }',
            "peripherals.renames.NOPE",
            "a known peripheral, renamed once",
        ),
        ('renames = { A = "B" }', "peripherals.renames.A", "a name no other peripheral has"),
        (
            'drop = ["A"]\n    renames = { A = "Z" }',
            "peripherals.renames.A",
            "a known peripheral, renamed once",
        ),
        (
            'renames = { A = "Z", B = "Z" }',
            "peripherals.renames.B",
            "a name no other peripheral has",
        ),
        ("", "peripherals", "a drop or a renames entry"),
    ],
)
def test_a_bad_peripheral_rename_is_an_error(
    tmp_path: Path, section: str, key: str, expected: str
) -> None:
    text = f"""
    format = 1
    [match]
    parts = ["TOY*"]
    [peripherals]
    {section}
    source = "probe"
    """
    path = _write_patch(tmp_path, text)
    target = _synthetic_target()
    before = copy.deepcopy(target)
    with pytest.raises(DescriptionError) as excinfo:
        apply_patches(load_patches([path], part="TOY1", svd_name="synthetic.svd"), target)
    assert excinfo.value.key == key
    assert excinfo.value.expected == expected
    assert target == before


def test_a_peripheral_renamed_in_two_files_is_an_error(tmp_path: Path) -> None:
    text = """
    format = 1
    [match]
    parts = ["TOY*"]
    [peripherals]
    renames = { A = "Z" }
    source = "probe"
    """
    first = _write_patch(tmp_path, text, "family.toml")
    second = _write_patch(tmp_path, text, "part.toml")
    target = _synthetic_target()
    with pytest.raises(DescriptionError) as excinfo:
        apply_patches(load_patches([first, second], part="TOY1", svd_name="synthetic.svd"), target)
    assert excinfo.value.file == str(second)
    assert excinfo.value.key == "peripherals.renames.A"


def test_a_rule_naming_a_dropped_peripheral_is_an_error(tmp_path: Path) -> None:
    text = """
    format = 1
    [match]
    parts = ["TOY*"]
    [peripherals]
    drop = ["A"]
    source = "probe"
    [[fields]]
    instances = ["A"]
    registers = ["SR"]
    fields = ["F"]
    on_write = "modify"
    source = "probe"
    """
    path = _write_patch(tmp_path, text)
    target = _synthetic_target()
    before = copy.deepcopy(target)
    patches = load_patches([path], part="TOY1", svd_name="synthetic.svd")
    with pytest.raises(DescriptionError) as excinfo:
        apply_patches(patches, target)
    assert excinfo.value.key == "fields[0].instances"
    assert target == before


def test_drop_without_source_is_an_error(tmp_path: Path) -> None:
    text = """
    format = 1
    [match]
    parts = ["TOY*"]
    [peripherals]
    drop = ["A"]
    """
    path = _write_patch(tmp_path, text)
    with pytest.raises(DescriptionError):
        load_patches([path], part="TOY1", svd_name="synthetic.svd")


@pytest.mark.timeout(30)
def test_u575_alias_rule_sets_98_peripherals(
    u575_sources: Sources, st_svd_u575: Path, st_cubemx_db: Path
) -> None:
    device = expand_svd(st_svd_u575.read_bytes(), file=str(st_svd_u575))
    part = read_part(
        (st_cubemx_db / "mcu" / "STM32U575QGIx.xml").read_bytes(), file="STM32U575QGIx.xml"
    )
    db_ips = {ip.instance: ip for ip in part.ips}
    target = target_from_svd(device, db_ips)
    assert u575_sources.rzone is not None
    target.regions = read_rzone(
        u575_sources.rzone.read_bytes(), file=str(u575_sources.rzone)
    ).regions
    target.db_part = part

    patches = load_patches([STM32U5_TOML], part="STM32U575QGIx", svd_name="STM32U575.svd")
    assert len(patches) == 1
    report = apply_patches(patches, target)

    aliased = [p for p in target.peripherals if p.alias_of is not None]
    assert report.aliased == 98
    assert len(aliased) == 98
    for peripheral in aliased:
        assert peripheral.alias_of is not None
        base_peripheral = target_peripheral(target, peripheral.alias_of)
        assert peripheral.base == base_peripheral.base + 0x10000000

    usart1 = target_peripheral(target, "USART1")
    sec_usart1 = target_peripheral(target, "SEC_USART1")
    assert sec_usart1.ip == usart1.ip == "USART"


_RAM = RegionDesc(
    name="SRAM",
    start=0x2000_0000,
    size=0x1000,
    kind=RegionKind.RAM,
    acc=RegionAccess(read=True, write=True, execute=True),
    secure=False,
)


def _memory_patch(tmp_path: Path, *entries: str) -> Path:
    lines = ",\n".join(f"  {entry}" for entry in entries)
    text = f"""
format = 1
[match]
parts = ["TOY*"]
[memory]
source = "probe"
add = [
{lines}
]
"""
    return _write_patch(tmp_path, text)


_OTP = (
    '{ name = "OTP", start = 0x0BFA0000, size = 0x400, kind = "rom", '
    "acc = { read = true, write = false, execute = false }, secure = false }"
)
_OTP_ALIAS = (
    '{ name = "OTP_S", start = 0x0FFA0000, size = 0x400, kind = "rom", '
    "acc = { read = true, write = false, execute = false }, secure = true, physical = 0x0BFA0000 }"
)


def test_memory_add_appends_regions_after_the_existing_ones(tmp_path: Path) -> None:
    target = _synthetic_target()
    target.regions = [copy.deepcopy(_RAM)]
    patches = load_patches(
        [_memory_patch(tmp_path, _OTP, _OTP_ALIAS)], part="TOY1", svd_name="synthetic.svd"
    )
    report = apply_patches(patches, target)
    assert report.regions_added == 2
    assert [r.name for r in target.regions] == ["SRAM", "OTP", "OTP_S"]
    otp, alias = target.regions[1], target.regions[2]
    assert (otp.start, otp.size, otp.kind, otp.secure, otp.physical) == (
        0x0BFA_0000,
        0x400,
        RegionKind.ROM,
        False,
        None,
    )
    assert otp.acc == RegionAccess(read=True, write=False, execute=False)
    assert (alias.secure, alias.physical) == (True, 0x0BFA_0000)


@pytest.mark.parametrize(
    ("entry", "reason"),
    [
        (
            '{ name = "SRAM", start = 0x10000000, size = 0x400, kind = "ram", '
            "acc = { read = true, write = true, execute = false }, secure = false }",
            "a region name not already used",
        ),
        (
            '{ name = "LOW", start = 0x1FFFFC00, size = 0x800, kind = "ram", '
            "acc = { read = true, write = true, execute = false }, secure = false }",
            "a range clear of region SRAM",
        ),
        (
            '{ name = "HIGH", start = 0x20000C00, size = 0x800, kind = "ram", '
            "acc = { read = true, write = true, execute = false }, secure = false }",
            "a range clear of region SRAM",
        ),
        (
            '{ name = "EMPTY", start = 0x30000000, size = 0, kind = "ram", '
            "acc = { read = true, write = true, execute = false }, secure = false }",
            "a non-empty range inside the 32-bit space",
        ),
        (
            '{ name = "WRAP", start = 0xFFFFFC00, size = 0x800, kind = "ram", '
            "acc = { read = true, write = true, execute = false }, secure = false }",
            "a non-empty range inside the 32-bit space",
        ),
        (
            '{ name = "HALF", start = 0x30000000, size = 0x200, kind = "ram", '
            "acc = { read = true, write = true, execute = false }, secure = false }",
            "a start and size in whole 1 KB pages",
        ),
        (
            '{ name = "SKEW", start = 0x30000200, size = 0x400, kind = "ram", '
            "acc = { read = true, write = true, execute = false }, secure = false }",
            "a start and size in whole 1 KB pages",
        ),
        (
            '{ name = "NOWHERE", start = 0x30000000, size = 0x400, kind = "ram", '
            "acc = { read = true, write = true, execute = false }, secure = true, "
            "physical = 0x40000000 }",
            "a physical range inside an existing region",
        ),
        (
            '{ name = "PAST", start = 0x30000000, size = 0x800, kind = "ram", '
            "acc = { read = true, write = true, execute = false }, secure = true, "
            "physical = 0x20000C00 }",
            "a physical range inside an existing region",
        ),
    ],
)
def test_memory_add_refuses_a_clash_an_overlap_or_a_bad_range(
    tmp_path: Path, entry: str, reason: str
) -> None:
    target = _synthetic_target()
    target.regions = [copy.deepcopy(_RAM)]
    before = copy.deepcopy(target)
    path = _memory_patch(tmp_path, _OTP, entry)
    patches = load_patches([path], part="TOY1", svd_name="synthetic.svd")
    with pytest.raises(DescriptionError) as excinfo:
        apply_patches(patches, target)
    name = entry.split('"')[1]
    assert excinfo.value.file == str(path)
    assert excinfo.value.key == f"memory.add.{name}"
    assert excinfo.value.expected == reason
    assert target == before


_BIT_BAND_PAIRS = "a bit_band window at 0x22000000 onto 0x20000000 or at 0x42000000 onto 0x40000000"


def _bit_band(name: str, start: int, size: int, physical: int | None, extra: str = "") -> str:
    target = ("" if physical is None else f", physical = {physical:#x}") + extra
    return (
        f'{{ name = "{name}", start = {start:#x}, size = {size:#x}, kind = "bit_band", '
        f"acc = {{ read = true, write = true, execute = false }}, secure = false{target} }}"
    )


def test_memory_add_takes_bit_band_windows_onto_sram_and_the_peripheral_range(
    tmp_path: Path,
) -> None:
    target = _synthetic_target()
    target.regions = [copy.deepcopy(_RAM)]
    path = _memory_patch(
        tmp_path,
        _bit_band("BB_SRAM", 0x2200_0000, 0x0200_0000, 0x2000_0000),
        _bit_band("BB_PERIPH", 0x4200_0000, 0x0200_0000, 0x4000_0000),
    )
    report = apply_patches(load_patches([path], part="TOY1", svd_name="synthetic.svd"), target)
    assert report.regions_added == 2
    added = {r.name: r for r in target.regions[1:]}
    assert [(r.kind, r.size, r.physical) for r in added.values()] == [
        (RegionKind.BIT_BAND, 0x0200_0000, 0x2000_0000),
        (RegionKind.BIT_BAND, 0x0200_0000, 0x4000_0000),
    ]


@pytest.mark.parametrize(
    ("entry", "reason"),
    [
        (
            _bit_band("SMALL", 0x2200_0000, 0x0100_0000, 0x2000_0000),
            "a bit_band region of 32 MB",
        ),
        (
            _bit_band("SKEW", 0x2200_0000, 0x0200_0000, 0x2008_0000),
            _BIT_BAND_PAIRS,
        ),
        (
            _bit_band("BARE", 0x2200_0000, 0x0200_0000, None),
            _BIT_BAND_PAIRS,
        ),
        (
            _bit_band("LOOSE", 0x3000_0000, 0x0200_0000, None),
            _BIT_BAND_PAIRS,
        ),
        (
            _bit_band("BB_TOP", 0x4400_0000, 0x0200_0000, 0x5FF0_0000),
            _BIT_BAND_PAIRS,
        ),
        (
            _bit_band("FLASHED", 0x2200_0000, 0x0200_0000, 0x0800_0000),
            _BIT_BAND_PAIRS,
        ),
        (
            _bit_band("CROSS", 0x2200_0000, 0x0200_0000, 0x4000_0000),
            _BIT_BAND_PAIRS,
        ),
        (
            _bit_band(
                "FILLED",
                0x2200_0000,
                0x0200_0000,
                0x2000_0000,
                ", content = [{ offset = 0, data = [1] }]",
            ),
            "a bit_band region with no content and no controller",
        ),
        (
            _bit_band("CTRL", 0x2200_0000, 0x0200_0000, 0x2000_0000, ', controller = "GTZC"'),
            "a bit_band region with no content and no controller",
        ),
    ],
)
def test_memory_add_refuses_a_bit_band_window_of_the_wrong_size_or_target(
    tmp_path: Path, entry: str, reason: str
) -> None:
    target = _synthetic_target()
    target.regions = [copy.deepcopy(_RAM)]
    before = copy.deepcopy(target)
    path = _memory_patch(tmp_path, entry)
    patches = load_patches([path], part="TOY1", svd_name="synthetic.svd")
    with pytest.raises(DescriptionError) as excinfo:
        apply_patches(patches, target)
    assert excinfo.value.key == f"memory.add.{entry.split('"')[1]}"
    assert excinfo.value.expected == reason
    assert target == before


def test_memory_add_refuses_two_added_regions_that_overlap(tmp_path: Path) -> None:
    target = _synthetic_target()
    path = _memory_patch(tmp_path, _OTP, _OTP.replace('"OTP"', '"OTP2"'))
    patches = load_patches([path], part="TOY1", svd_name="synthetic.svd")
    with pytest.raises(DescriptionError) as excinfo:
        apply_patches(patches, target)
    assert excinfo.value.key == "memory.add.OTP2"


def _controller_patch(tmp_path: Path, controller: str, *entries: str) -> Path:
    lines = ",\n".join(f"  {entry}" for entry in entries)
    text = f"""
format = 1
[match]
parts = ["TOY*"]
[memory]
source = "probe"
controller = {{ {controller} }}
add = [
{lines}
]
"""
    return _write_patch(tmp_path, text)


def test_memory_controller_names_the_peripheral_serving_stores(tmp_path: Path) -> None:
    target = _synthetic_target()
    target.regions = [copy.deepcopy(_RAM)]
    path = _controller_patch(tmp_path, 'OTP = "A", OTP_S = "C"', _OTP, _OTP_ALIAS)
    report = apply_patches(load_patches([path], part="TOY1", svd_name="synthetic.svd"), target)
    assert report.controllers_set == 2
    assert [(r.name, r.controller) for r in target.regions] == [
        ("SRAM", None),
        ("OTP", "A"),
        ("OTP_S", "C"),
    ]


def test_memory_controller_alone_needs_no_added_region(tmp_path: Path) -> None:
    target = _synthetic_target()
    target.regions = [copy.deepcopy(_RAM)]
    target.regions[0].acc = RegionAccess(read=True, write=False, execute=True)
    text = """
format = 1
[match]
parts = ["TOY*"]
[memory]
source = "probe"
controller = { SRAM = "D" }
"""
    report = apply_patches(
        load_patches([_write_patch(tmp_path, text)], part="TOY1", svd_name="synthetic.svd"),
        target,
    )
    assert report.controllers_set == 1
    assert report.regions_added == 0
    assert target.regions[0].controller == "D"


@pytest.mark.parametrize(
    ("controller", "region", "reason"),
    [
        ('NOWHERE = "A"', "NOWHERE", "an existing region"),
        ('SRAM = "A"', "SRAM", "a read-only region"),
        ('OTP = "NOPE"', "OTP", "a peripheral of the description that is not an alias"),
    ],
)
def test_memory_controller_refuses_a_bad_region_or_peripheral(
    tmp_path: Path, controller: str, region: str, reason: str
) -> None:
    target = _synthetic_target()
    target.regions = [copy.deepcopy(_RAM)]
    before = copy.deepcopy(target)
    path = _controller_patch(tmp_path, controller, _OTP)
    patches = load_patches([path], part="TOY1", svd_name="synthetic.svd")
    with pytest.raises(DescriptionError) as excinfo:
        apply_patches(patches, target)
    assert excinfo.value.file == str(path)
    assert excinfo.value.key == f"memory.controller.{region}"
    assert excinfo.value.expected == reason
    assert target == before


def _fill_patch(tmp_path: Path, fill: str, *entries: str) -> Path:
    lines = ",\n".join(f"  {entry}" for entry in entries)
    text = f"""
format = 1
[match]
parts = ["TOY*"]
[memory]
source = "probe"
fill = {{ {fill} }}
add = [
{lines}
]
"""
    return _write_patch(tmp_path, text)


def test_memory_fill_sets_the_erased_byte_of_a_rom_region(tmp_path: Path) -> None:
    target = _synthetic_target()
    target.regions = [copy.deepcopy(_RAM)]
    path = _fill_patch(tmp_path, "OTP = 0", _OTP)
    report = apply_patches(load_patches([path], part="TOY1", svd_name="synthetic.svd"), target)
    assert report.fills_set == 1
    assert [(r.name, r.fill) for r in target.regions] == [("SRAM", None), ("OTP", 0)]


@pytest.mark.parametrize(
    ("fill", "region", "reason"),
    [
        ("NOWHERE = 0", "NOWHERE", "an existing region"),
        ("SRAM = 0", "SRAM", "a rom region that is not an alias"),
        ("OTP_S = 0", "OTP_S", "a rom region that is not an alias"),
        ("OTP = 256", "OTP", "a byte value, 0 to 255"),
    ],
)
def test_memory_fill_refuses_a_bad_region_or_value(
    tmp_path: Path, fill: str, region: str, reason: str
) -> None:
    target = _synthetic_target()
    target.regions = [copy.deepcopy(_RAM)]
    before = copy.deepcopy(target)
    path = _fill_patch(tmp_path, fill, _OTP, _OTP_ALIAS)
    patches = load_patches([path], part="TOY1", svd_name="synthetic.svd")
    with pytest.raises(DescriptionError) as excinfo:
        apply_patches(patches, target)
    assert excinfo.value.file == str(path)
    assert excinfo.value.key == f"memory.fill.{region}"
    assert excinfo.value.expected == reason
    assert target == before


def test_memory_controller_refuses_a_bit_band_region(tmp_path: Path) -> None:
    target = _synthetic_target()
    target.regions = [copy.deepcopy(_RAM)]
    before = copy.deepcopy(target)
    bit_band = _bit_band("BB", 0x2200_0000, 0x0200_0000, 0x2000_0000)
    path = _controller_patch(tmp_path, 'BB = "A"', bit_band)
    patches = load_patches([path], part="TOY1", svd_name="synthetic.svd")
    with pytest.raises(DescriptionError) as excinfo:
        apply_patches(patches, target)
    assert excinfo.value.key == "memory.controller.BB"
    assert excinfo.value.expected == "a region of a kind other than bit_band"
    assert target == before


def test_memory_controller_refuses_a_second_controller(tmp_path: Path) -> None:
    target = _synthetic_target()
    first = _controller_patch(tmp_path, 'OTP = "A"', _OTP)
    second = tmp_path / "second.toml"
    second.write_text(
        """
format = 1
[match]
parts = ["TOY*"]
[memory]
source = "probe"
controller = { OTP = "C" }
""",
        encoding="utf-8",
    )
    patches = load_patches([first, second], part="TOY1", svd_name="synthetic.svd")
    with pytest.raises(DescriptionError) as excinfo:
        apply_patches(patches, target)
    assert excinfo.value.key == "memory.controller.OTP"
    assert excinfo.value.expected == "a region without a controller"


def test_memory_controller_refuses_a_dropped_peripheral(tmp_path: Path) -> None:
    target = _synthetic_target()
    text = f"""
format = 1
[match]
parts = ["TOY*"]
[peripherals]
source = "probe"
drop = ["C"]
[memory]
source = "probe"
controller = {{ OTP = "C" }}
add = [{_OTP}]
"""
    patches = load_patches([_write_patch(tmp_path, text)], part="TOY1", svd_name="synthetic.svd")
    with pytest.raises(DescriptionError) as excinfo:
        apply_patches(patches, target)
    assert excinfo.value.key == "memory.controller.OTP"
    assert excinfo.value.expected == "a peripheral of the description that is not an alias"


def test_memory_without_add_alias_controller_or_fill_is_refused(tmp_path: Path) -> None:
    text = """
format = 1
[match]
parts = ["TOY*"]
[memory]
source = "probe"
"""
    path = _write_patch(tmp_path, text)
    patches = load_patches([path], part="TOY1", svd_name="synthetic.svd")
    with pytest.raises(DescriptionError) as excinfo:
        apply_patches(patches, _synthetic_target())
    assert excinfo.value.key == "memory"
    assert excinfo.value.expected == "an add, alias, eeprom, controller or fill entry"


def test_memory_controller_refuses_an_alias(tmp_path: Path) -> None:
    target = _synthetic_target()
    text = f"""
format = 1
[match]
parts = ["TOY*"]
[aliases]
prefix = "SEC_"
offset = 0x10000000
[memory]
source = "probe"
controller = {{ OTP = "SEC_D" }}
add = [{_OTP}]
"""
    patches = load_patches([_write_patch(tmp_path, text)], part="TOY1", svd_name="synthetic.svd")
    with pytest.raises(DescriptionError) as excinfo:
        apply_patches(patches, target)
    assert excinfo.value.key == "memory.controller.OTP"
    assert excinfo.value.expected == "a peripheral of the description that is not an alias"


_NEW_FIELDS = '[{ name = "LOW", lsb = 0, width = 3 }, { name = "HIGH", lsb = 3, width = 3 }]'


def _register_patch(tmp_path: Path, entry: str, *, extra: str = "") -> Path:
    text = f"""
format = 1
[match]
parts = ["TOY*"]
[aliases]
prefix = "SEC_"
offset = 0x10000000
{extra}
[[registers]]
{entry}
source = "probe"
"""
    return _write_patch(tmp_path, text)


def _register_entry(**overrides: str) -> str:
    keys = {
        "peripheral": '"D"',
        "name": '"NSCR"',
        "offset": "0x08",
        "width": "32",
        "reset": "0x3F",
        "acc": '"read_write"',
        "fields": _NEW_FIELDS,
    } | overrides
    return "\n".join(f"{key} = {value}" for key, value in keys.items())


def test_registers_add_lands_in_the_peripheral_and_its_aliases(tmp_path: Path) -> None:
    target = _synthetic_target()
    fields_rule = """
[[fields]]
instances = ["D"]
registers = ["NSCR"]
fields = ["LOW"]
on_write = "one_to_clear"
source = "probe"
"""
    path = _register_patch(tmp_path, _register_entry(offset="0x04"), extra=fields_rule)
    report = apply_patches(load_patches([path], part="TOY1", svd_name="synthetic.svd"), target)
    assert report.registers_added == 1
    for name in ("D", "SEC_D"):
        peripheral = target_peripheral(target, name)
        assert [(r.name, r.offset) for r in peripheral.registers] == [("CR", 0), ("NSCR", 4)]
    added = target_peripheral(target, "D").registers[1]
    assert (added.width, added.reset, added.reset_mask, added.acc) == (
        32,
        0x3F,
        0xFFFF_FFFF,
        Access.READ_WRITE,
    )
    assert [(f.name, f.lsb, f.width, f.acc) for f in added.fields] == [
        ("HIGH", 3, 3, Access.READ_WRITE),
        ("LOW", 0, 3, Access.READ_WRITE),
    ]
    assert added.fields[1].on_write == WriteEffect.ONE_TO_CLEAR
    assert target_peripheral(target, "SEC_D").registers[1].fields[1].on_write == (
        WriteEffect.ONE_TO_CLEAR
    )


@pytest.mark.parametrize(
    ("overrides", "key", "reason"),
    [
        (
            {"peripheral": '"Z"'},
            "peripheral",
            "a peripheral of the description that is not an alias",
        ),
        (
            {"peripheral": '"SEC_D"'},
            "peripheral",
            "a peripheral of the description that is not an alias",
        ),
        ({"width": "24"}, "width", "8, 16 or 32"),
        ({"offset": "0x06"}, "offset", "an offset aligned to 4 inside 0x400"),
        ({"offset": "0x400"}, "offset", "an offset aligned to 4 inside 0x400"),
        ({"width": "16", "offset": "0x3FE", "reset": "0x10000"}, "reset", "a value of 16 bits"),
        ({"name": '"CR"'}, "name", "a name not used in D"),
        ({"offset": "0x00"}, "offset", "a range clear of CR"),
        ({"width": "8", "offset": "0x03", "reset": "0"}, "offset", "a range clear of CR"),
        (
            {"fields": '[{ name = "TOP", lsb = 30, width = 3 }]'},
            "fields.TOP",
            "bits inside the 32-bit register",
        ),
        (
            {"fields": '[{ name = "A", lsb = 0, width = 3 }, { name = "B", lsb = 2, width = 2 }]'},
            "fields.B",
            "bits clear of the other fields",
        ),
        (
            {"fields": '[{ name = "A", lsb = 0, width = 1 }, { name = "A", lsb = 4, width = 1 }]'},
            "fields.A",
            "each name once",
        ),
    ],
)
def test_registers_add_refuses_a_bad_register(
    tmp_path: Path, overrides: dict[str, str], key: str, reason: str
) -> None:
    target = _synthetic_target()
    before = copy.deepcopy(target)
    path = _register_patch(tmp_path, _register_entry(**overrides))
    patches = load_patches([path], part="TOY1", svd_name="synthetic.svd")
    with pytest.raises(DescriptionError) as excinfo:
        apply_patches(patches, target)
    assert excinfo.value.file == str(path)
    assert excinfo.value.key == f"registers[0].{key}"
    assert excinfo.value.expected == reason
    assert target == before


def _size_patch(tmp_path: Path, size: str, peripheral: str = '"D"') -> Path:
    text = f"""
format = 1
[match]
parts = ["TOY*"]
[aliases]
prefix = "SEC_"
offset = 0x10000000

[[peripheral_sizes]]
peripheral = {peripheral}
size = {size}
source = "probe"
"""
    return _write_patch(tmp_path, text)


def test_peripheral_sizes_grow_the_peripheral_and_its_aliases(tmp_path: Path) -> None:
    target = _synthetic_target()
    path = _size_patch(tmp_path, "0x2000")
    report = apply_patches(load_patches([path], part="TOY1", svd_name="synthetic.svd"), target)
    assert report.sizes_set == 1
    assert [target_peripheral(target, n).size for n in ("D", "SEC_D")] == [0x2000, 0x2000]


@pytest.mark.parametrize(
    ("size", "peripheral", "reason"),
    [
        ("0x2000", '"Z"', "a peripheral of the description that is not an alias"),
        ("0x2000", '"SEC_D"', "a peripheral of the description that is not an alias"),
        ("0x100", '"D"', "a size of at least 0x400"),
    ],
)
def test_peripheral_sizes_refuse_a_bad_rule(
    tmp_path: Path, size: str, peripheral: str, reason: str
) -> None:
    target = _synthetic_target()
    before = copy.deepcopy(target)
    path = _size_patch(tmp_path, size, peripheral)
    patches = load_patches([path], part="TOY1", svd_name="synthetic.svd")
    with pytest.raises(DescriptionError) as excinfo:
        apply_patches(patches, target)
    assert excinfo.value.file == str(path)
    assert excinfo.value.expected == reason
    assert target == before


def test_registers_add_refuses_two_adds_at_one_offset(tmp_path: Path) -> None:
    target = _synthetic_target()
    second = f"""
[[registers]]
{_register_entry(name='"NSCR2"')}
source = "probe"
"""
    path = _register_patch(tmp_path, _register_entry(), extra=second)
    with pytest.raises(DescriptionError) as excinfo:
        apply_patches(load_patches([path], part="TOY1", svd_name="synthetic.svd"), target)
    assert excinfo.value.key == "registers[1].offset"
    assert excinfo.value.expected == "a range clear of NSCR2"


def test_registers_add_needs_a_source(tmp_path: Path) -> None:
    text = f"""
format = 1
[match]
parts = ["TOY*"]
[[registers]]
{_register_entry()}
"""
    with pytest.raises(DescriptionError) as excinfo:
        load_patches([_write_patch(tmp_path, text)], part="TOY1", svd_name="synthetic.svd")
    assert excinfo.value.key == "registers[0].source"
    assert excinfo.value.expected == "required"


_SIG_REGIONS = f"""
[memory]
source = "probe"
add = [{_OTP}, {_OTP_ALIAS}]
"""


def _signature_patch(tmp_path: Path, name: str = "patch.toml", **overrides: str) -> Path:
    keys = {
        "region": '"OTP"',
        "package": "0x100",
        "uid": "0x300",
        "flash_size": "0x3A0",
        "uid_words": "[0x11, 0x22, 0x33]",
        "packages": '{ "LQFP64" = 0x00, "LQFP64 SMPS" = 0x08, "LQFP100 DSI SMPS" = 0x14 }',
        "source": '"probe"',
    } | overrides
    body = "\n".join(f"{key} = {value}" for key, value in keys.items())
    text = f"""
format = 1
[match]
parts = ["TOY*"]
{_SIG_REGIONS if name == "patch.toml" else ""}
[signature]
{body}
"""
    return _write_patch(tmp_path, text, name)


def _part(ref_name: str = "TOY1", package: str = "LQFP64", *ips: str) -> DbPart:
    return DbPart(
        ref_name=ref_name,
        family="TOY",
        line="TOY",
        die="DIE1",
        ram_kib=[64],
        flash_kib=[1024],
        ips=[DbIp(instance=ip, name=ip, version="") for ip in ips],
        package=package,
    )


@pytest.mark.parametrize(
    ("ref_name", "smps"),
    [
        ("STM32U575ZITxQ", True),
        ("STM32U575QGIx", False),
        ("STM32H563VITxQ", True),
        ("STM32H573AIIx", False),
    ],
)
def test_an_smps_part_is_a_refname_ending_in_q(ref_name: str, smps: bool) -> None:
    assert is_smps_part(ref_name) is smps


def _signed(tmp_path: Path, part: DbPart | None, *paths: Path) -> PatchTarget:
    target = _synthetic_target()
    target.db_part = part
    files = list(paths) or [_signature_patch(tmp_path)]
    apply_patches(load_patches(files, part="TOY1", svd_name="synthetic.svd"), target)
    return target


def _content(target: PatchTarget, region: str) -> list[tuple[int, bytes]]:
    found = next(r for r in target.regions if r.name == region)
    return [(piece.offset, bytes(piece.data)) for piece in found.content or []]


def test_signature_writes_package_uid_and_flash_size_into_its_region(tmp_path: Path) -> None:
    target = _synthetic_target()
    target.db_part = _part()
    patches = load_patches([_signature_patch(tmp_path)], part="TOY1", svd_name="synthetic.svd")
    report = apply_patches(patches, target)
    assert report.signature_words == 3
    assert _content(target, "OTP") == [
        (0x100, bytes.fromhex("0000")),
        (0x300, bytes.fromhex("110000002200000033000000")),
        (0x3A0, (1024).to_bytes(2, "little")),
    ]
    assert _content(target, "OTP_S") == []


def test_signature_content_entries_land_in_its_region_beside_the_words(
    tmp_path: Path,
) -> None:
    target = _synthetic_target()
    target.db_part = _part()
    path = _signature_patch(
        tmp_path, content="[{ offset = 0x3A5, data = [0xEB, 0x19] }, { offset = 0x10, data = [7] }]"
    )
    report = apply_patches(load_patches([path], part="TOY1", svd_name="synthetic.svd"), target)
    assert report.signature_words == 5
    assert _content(target, "OTP") == [
        (0x10, b"\x07"),
        (0x100, bytes.fromhex("0000")),
        (0x300, bytes.fromhex("110000002200000033000000")),
        (0x3A0, (1024).to_bytes(2, "little")),
        (0x3A5, b"\xeb\x19"),
    ]


@pytest.mark.parametrize(
    ("part", "code"),
    [
        (_part("TOY1Q"), b"\x08\x00"),
        (_part("TOY1Q", "LQFP100", "DSIHOST"), b"\x14\x00"),
        (_part("TOY1", "LQFP100", "DSIHOST"), None),
        (_part("TOY1", "UFQFPN48"), None),
    ],
)
def test_signature_package_code_follows_package_dsi_and_smps(
    tmp_path: Path, part: DbPart, code: bytes | None
) -> None:
    pieces = dict(_content(_signed(tmp_path, part), "OTP"))
    assert pieces.get(0x100) == code
    assert pieces[0x3A0] == (1024).to_bytes(2, "little")


@pytest.mark.parametrize(
    ("overrides", "key", "reason"),
    [
        (
            {"region": '"NOPE"'},
            "signature.region",
            "a read-only region of the description, not an alias",
        ),
        (
            {"region": '"OTP_S"'},
            "signature.region",
            "a read-only region of the description, not an alias",
        ),
        (
            {"region": '"SRAM"'},
            "signature.region",
            "a read-only region of the description, not an alias",
        ),
        ({"uid_words": "[1, 2]"}, "signature.uid_words", "three 32-bit words"),
        (
            {"packages": '{ "LQFP64" = 0x20 }'},
            "signature.packages.LQFP64",
            "a PKG code, 0 to 0x1f",
        ),
        (
            {"packages": '{ "LQFP64" = -1 }'},
            "signature.packages.LQFP64",
            "a PKG code, 0 to 0x1f",
        ),
        ({"uid_words": "[1, 2, 0x100000000]"}, "signature.uid_words", "three 32-bit words"),
        (
            {"flash_size": "0x3FF"},
            "signature.flash_size",
            "an offset leaving 2 bytes inside OTP",
        ),
        ({"uid": "0x3F8"}, "signature.uid", "an offset leaving 12 bytes inside OTP"),
        ({"uid": "0x0F8"}, "signature.package", "bytes clear of the content at 0xf8"),
        ({"flash_size": "0x30A"}, "signature.uid", "bytes clear of the content at 0x30a"),
        (
            {"content": "[{ offset = 0x200, data = [] }]"},
            "signature.content[0].data",
            "bytes, at least one",
        ),
        (
            {"content": "[{ offset = 0x200, data = [1] }, { offset = 0x210, data = [0x100] }]"},
            "signature.content[1].data",
            "bytes, at least one",
        ),
        (
            {"content": "[{ offset = 0x3FF, data = [1, 2] }]"},
            "signature.content[0]",
            "an offset leaving 2 bytes inside OTP",
        ),
        (
            {"content": "[{ offset = 0x305, data = [1] }]"},
            "signature.content[0]",
            "bytes clear of the content at 0x300",
        ),
    ],
)
def test_signature_refuses_a_bad_region_word_or_layout(
    tmp_path: Path, overrides: dict[str, str], key: str, reason: str
) -> None:
    target = _synthetic_target()
    target.regions = [copy.deepcopy(_RAM)]
    target.db_part = _part()
    before = copy.deepcopy(target)
    path = _signature_patch(tmp_path, **overrides)
    with pytest.raises(DescriptionError) as excinfo:
        apply_patches(load_patches([path], part="TOY1", svd_name="synthetic.svd"), target)
    assert (excinfo.value.file, excinfo.value.key, excinfo.value.expected) == (
        str(path),
        key,
        reason,
    )
    assert target == before


def test_signature_needs_the_cubemx_part(tmp_path: Path) -> None:
    with pytest.raises(DescriptionError) as excinfo:
        _signed(tmp_path, None)
    assert (excinfo.value.key, excinfo.value.expected) == (
        "signature",
        "the CubeMX part of the description",
    )


def test_a_second_signature_over_the_same_bytes_is_refused(tmp_path: Path) -> None:
    first = _signature_patch(tmp_path)
    second = _signature_patch(tmp_path, "second.toml")
    with pytest.raises(DescriptionError) as excinfo:
        _signed(tmp_path, _part(), first, second)
    assert (excinfo.value.file, excinfo.value.key) == (str(second), "signature.flash_size")


def _l1_signature(tmp_path: Path, **overrides: str) -> Path:
    keys = {
        "region": '"OTP"',
        "uid": "0x50",
        "flash_size": "0x4C",
        "uid_words": "[0x11, 0x22, 0x33]",
        "uid_offsets": "[0, 4, 0x14]",
        "source": '"probe"',
    } | overrides
    body = "\n".join(f"{key} = {value}" for key, value in keys.items())
    text = f"""
format = 1
[match]
parts = ["TOY*"]
{_SIG_REGIONS}
[signature]
{body}
"""
    return _write_patch(tmp_path, text)


def test_signature_uid_words_land_at_their_offsets_from_the_base(tmp_path: Path) -> None:
    target = _signed(tmp_path, _part(), _l1_signature(tmp_path))
    assert _content(target, "OTP") == [
        (0x4C, (1024).to_bytes(2, "little")),
        (0x50, bytes.fromhex("1100000022000000")),
        (0x64, bytes.fromhex("33000000")),
    ]


def test_signature_uid_words_are_contiguous_without_offsets(tmp_path: Path) -> None:
    path = _signature_patch(tmp_path)
    assert "uid_offsets" not in path.read_text()
    assert dict(_content(_signed(tmp_path, _part(), path), "OTP"))[0x300] == bytes.fromhex(
        "110000002200000033000000"
    )


def test_signature_uid_offsets_reorder_the_words(tmp_path: Path) -> None:
    path = _l1_signature(tmp_path, uid_offsets="[8, 0, 4]")
    pieces = dict(_content(_signed(tmp_path, _part(), path), "OTP"))
    assert pieces[0x50] == bytes.fromhex("220000003300000011000000")


def test_signature_without_package_writes_no_package_word(tmp_path: Path) -> None:
    target = _synthetic_target()
    target.db_part = _part("TOY1Q")
    report = apply_patches(
        load_patches([_l1_signature(tmp_path)], part="TOY1", svd_name="synthetic.svd"), target
    )
    assert report.signature_words == 2


@pytest.mark.parametrize(
    ("overrides", "key", "reason"),
    [
        ({"uid_offsets": "[0, 4]"}, "signature.uid_offsets", "three offsets, 0 to 0xffff"),
        ({"uid_offsets": "[0, 4, 0x10000]"}, "signature.uid_offsets", "three offsets, 0 to 0xffff"),
        ({"uid_offsets": "[0, 4, -1]"}, "signature.uid_offsets", "three offsets, 0 to 0xffff"),
        ({"uid_offsets": "[0, 2, 8]"}, "signature.uid", "bytes clear of the content at 0x50"),
        ({"uid_offsets": "[0, 4, 0x3C0]"}, "signature.uid", "an offset leaving 4 bytes inside OTP"),
        ({"package": "0x100"}, "signature.packages", "packages with package, or neither"),
        (
            {"packages": '{ "LQFP64" = 0 }'},
            "signature.packages",
            "packages with package, or neither",
        ),
    ],
)
def test_signature_refuses_a_bad_uid_layout_or_half_a_package(
    tmp_path: Path, overrides: dict[str, str], key: str, reason: str
) -> None:
    target = _synthetic_target()
    target.db_part = _part()
    before = copy.deepcopy(target)
    path = _l1_signature(tmp_path, **overrides)
    with pytest.raises(DescriptionError) as excinfo:
        apply_patches(load_patches([path], part="TOY1", svd_name="synthetic.svd"), target)
    assert (excinfo.value.key, excinfo.value.expected) == (key, reason)
    assert target == before


def test_signature_flash_size_codes_replace_the_size_with_the_code_of_the_part(
    tmp_path: Path,
) -> None:
    path = _l1_signature(tmp_path, flash_size_codes="{ 1024 = 7, 512 = 9 }")
    pieces = dict(_content(_signed(tmp_path, _part(), path), "OTP"))
    assert pieces[0x4C] == (7).to_bytes(2, "little")


def test_signature_flash_size_codes_may_code_the_size_zero(tmp_path: Path) -> None:
    path = _l1_signature(tmp_path, flash_size_codes="{ 1024 = 0, 256 = 1 }")
    pieces = dict(_content(_signed(tmp_path, _part(), path), "OTP"))
    assert pieces[0x4C] == bytes(2)


def test_signature_without_flash_size_codes_writes_the_size_in_kib(tmp_path: Path) -> None:
    pieces = dict(_content(_signed(tmp_path, _part(), _l1_signature(tmp_path)), "OTP"))
    assert pieces[0x4C] == (1024).to_bytes(2, "little")


@pytest.mark.parametrize(
    ("codes", "key", "reason"),
    [
        ("{ 256 = 1 }", "signature.flash_size_codes", "a code for a flash of 1024 KiB"),
        (
            "{ 1024 = 65536 }",
            "signature.flash_size_codes.1024",
            "a flash size in KiB mapped to a 16-bit code",
        ),
        (
            "{ 1024 = -1 }",
            "signature.flash_size_codes.1024",
            "a flash size in KiB mapped to a 16-bit code",
        ),
        (
            "{ 1024 = 1, big = 2 }",
            "signature.flash_size_codes.big",
            "a flash size in KiB mapped to a 16-bit code",
        ),
    ],
)
def test_signature_refuses_flash_size_codes_that_do_not_fit_the_part(
    tmp_path: Path, codes: str, key: str, reason: str
) -> None:
    target = _synthetic_target()
    target.db_part = _part()
    before = copy.deepcopy(target)
    path = _l1_signature(tmp_path, flash_size_codes=codes)
    with pytest.raises(DescriptionError) as excinfo:
        apply_patches(load_patches([path], part="TOY1", svd_name="synthetic.svd"), target)
    assert (excinfo.value.key, excinfo.value.expected) == (key, reason)
    assert target == before


def _reset_patch(tmp_path: Path, peripheral: str, register: str, reset: str) -> Path:
    text = f"""
format = 1
[match]
parts = ["TOY*"]
[aliases]
prefix = "SEC_"
offset = 0x10000000

[[resets]]
peripheral = {peripheral}
register = {register}
reset = {reset}
source = "probe"
"""
    return _write_patch(tmp_path, text)


def test_resets_set_the_register_reset_in_the_peripheral_and_its_aliases(tmp_path: Path) -> None:
    target = _synthetic_target()
    path = _reset_patch(tmp_path, '"D"', '"CR"', "0x1")
    report = apply_patches(load_patches([path], part="TOY1", svd_name="synthetic.svd"), target)
    assert report.resets_set == 1
    for name in ("D", "SEC_D"):
        register = target_peripheral(target, name).registers[0]
        assert (register.name, register.reset) == ("CR", 0x1)
        assert register.reset_mask == (1 << register.width) - 1


@pytest.mark.parametrize(
    ("peripheral", "register", "reset", "key", "reason"),
    [
        ('"Z"', '"CR"', "0", "peripheral", "a peripheral of the description that is not an alias"),
        (
            '"SEC_D"',
            '"CR"',
            "0",
            "peripheral",
            "a peripheral of the description that is not an alias",
        ),
        ('"D"', '"NOPE"', "0", "register", "a register of D"),
    ],
)
def test_resets_refuse_a_bad_rule(
    tmp_path: Path, peripheral: str, register: str, reset: str, key: str, reason: str
) -> None:
    target = _synthetic_target()
    before = copy.deepcopy(target)
    path = _reset_patch(tmp_path, peripheral, register, reset)
    patches = load_patches([path], part="TOY1", svd_name="synthetic.svd")
    with pytest.raises(DescriptionError) as excinfo:
        apply_patches(patches, target)
    assert excinfo.value.file == str(path)
    assert excinfo.value.key == f"resets[0].{key}"
    assert excinfo.value.expected == reason
    assert target == before


def test_resets_refuse_a_value_wider_than_the_register(tmp_path: Path) -> None:
    target = _synthetic_target()
    before = copy.deepcopy(target)
    entry = _register_entry(width="16", offset="0x08", reset="0")
    path = _write_patch(
        tmp_path,
        f"""
format = 1
[match]
parts = ["TOY*"]
[aliases]
prefix = "SEC_"
offset = 0x10000000

[[registers]]
{entry}
source = "probe"

[[resets]]
peripheral = "D"
register = "NSCR"
reset = 0x10000
source = "probe"
""",
    )
    patches = load_patches([path], part="TOY1", svd_name="synthetic.svd")
    with pytest.raises(DescriptionError) as excinfo:
        apply_patches(patches, target)
    assert excinfo.value.key == "resets[0].reset"
    assert excinfo.value.expected == "a value of 16 bits"
    assert target == before


def test_resets_refuse_a_second_rule_on_one_register(tmp_path: Path) -> None:
    target = _synthetic_target()
    before = copy.deepcopy(target)
    rule = """
[[resets]]
peripheral = "D"
register = "CR"
reset = 0x1
source = "probe"
"""
    path = _write_patch(
        tmp_path,
        f"""
format = 1
[match]
parts = ["TOY*"]
{rule}
{rule}
""",
    )
    patches = load_patches([path], part="TOY1", svd_name="synthetic.svd")
    with pytest.raises(DescriptionError) as excinfo:
        apply_patches(patches, target)
    assert excinfo.value.key == "resets[1].register"
    assert excinfo.value.expected == "a register no earlier rule resets"
    assert target == before


def _alternates_target() -> PatchTarget:
    target = _synthetic_target()
    for peripheral in target.peripherals:
        if peripheral.name == "A":
            peripheral.alternates = [
                AlternateDesc(pin=1, af=2, signal="x_a"),
                AlternateDesc(pin=9, af=13, signal="x_b"),
                AlternateDesc(pin=9, af=5, signal="x_c"),
            ]
    return target


def _alternates_patch(tmp_path: Path, *entries: str) -> Path:
    body = ",\n".join(entries)
    return _write_patch(
        tmp_path,
        f"""
    format = 1
    [match]
    parts = ["TOY*"]
    [alternates]
    drop = [{body}]
    """,
    )


def _drop(
    peripheral: str, pin: int, af: int, signal: str, source: str = ', source = "probe"'
) -> str:
    return f'{{ peripheral = "{peripheral}", pin = {pin}, af = {af}, signal = "{signal}"{source} }}'


def test_alternates_drop_removes_exactly_the_named_entries(tmp_path: Path) -> None:
    path = _alternates_patch(tmp_path, _drop("A", 9, 13, "x_b"))
    target = _alternates_target()
    patches = load_patches([path], part="TOY1", svd_name="synthetic.svd")
    assert apply_alternate_drops(patches, target.peripherals) == 1
    kept = next(p for p in target.peripherals if p.name == "A").alternates
    assert kept == [
        AlternateDesc(pin=1, af=2, signal="x_a"),
        AlternateDesc(pin=9, af=5, signal="x_c"),
    ]


@pytest.mark.parametrize(
    "entry",
    [
        _drop("A", 9, 13, "x_nope"),
        _drop("A", 9, 12, "x_b"),
        _drop("A", 8, 13, "x_b"),
        _drop("B", 9, 13, "x_b"),
        _drop("NOPE", 9, 13, "x_b"),
    ],
)
def test_alternates_drop_naming_an_absent_entry_is_an_error(tmp_path: Path, entry: str) -> None:
    path = _alternates_patch(tmp_path, entry)
    target = _alternates_target()
    patches = load_patches([path], part="TOY1", svd_name="synthetic.svd")
    with pytest.raises(DescriptionError) as excinfo:
        apply_alternate_drops(patches, target.peripherals)
    assert excinfo.value.key == "alternates.drop[0]"


def test_alternates_drop_of_one_entry_twice_or_after_an_error_changes_nothing(
    tmp_path: Path,
) -> None:
    path = _alternates_patch(tmp_path, _drop("A", 1, 2, "x_a"), _drop("A", 1, 2, "x_a"))
    target = _alternates_target()
    before = copy.deepcopy(target.peripherals)
    patches = load_patches([path], part="TOY1", svd_name="synthetic.svd")
    with pytest.raises(DescriptionError) as excinfo:
        apply_alternate_drops(patches, target.peripherals)
    assert excinfo.value.key == "alternates.drop[1]"
    assert target.peripherals == before


def test_alternates_drop_without_a_source_is_an_error(tmp_path: Path) -> None:
    path = _alternates_patch(tmp_path, _drop("A", 1, 2, "x_a", source=""))
    with pytest.raises(DescriptionError) as excinfo:
        load_patches([path], part="TOY1", svd_name="synthetic.svd")
    assert excinfo.value.key == "alternates.drop[0].source"


def test_alternates_drop_with_an_empty_source_is_an_error(tmp_path: Path) -> None:
    path = _alternates_patch(tmp_path, _drop("A", 1, 2, "x_a", source=', source = ""'))
    with pytest.raises(DescriptionError) as excinfo:
        load_patches([path], part="TOY1", svd_name="synthetic.svd")
    assert excinfo.value.key == "alternates.drop[0].source"


@pytest.mark.parametrize(
    ("pin", "af", "key"),
    [(16, 2, "pin"), (-1, 2, "pin"), (1, 16, "af"), (1, -1, "af")],
)
def test_alternates_drop_pin_and_af_are_four_bit(
    tmp_path: Path, pin: int, af: int, key: str
) -> None:
    path = _alternates_patch(tmp_path, _drop("A", pin, af, "x_a"))
    with pytest.raises(DescriptionError) as excinfo:
        load_patches([path], part="TOY1", svd_name="synthetic.svd")
    assert excinfo.value.key == f"alternates.drop[0].{key}"


def test_alternates_drop_accepts_pin_15_and_af_15(tmp_path: Path) -> None:
    path = _alternates_patch(tmp_path, _drop("A", 15, 15, "x_a"))
    load_patches([path], part="TOY1", svd_name="synthetic.svd")


def _add_patch(tmp_path: Path, *entries: str) -> Path:
    body = ",\n".join(entries)
    return _write_patch(
        tmp_path,
        f"""
    format = 1
    [match]
    parts = ["TOY*"]
    [alternates]
    add = [{body}]
    """,
    )


def _add_load(tmp_path: Path, *entries: str) -> list[LoadedPatch]:
    return load_patches([_add_patch(tmp_path, *entries)], part="TOY1", svd_name="synthetic.svd")


def test_alternates_add_inserts_in_sorted_order_and_counts(tmp_path: Path) -> None:
    patches = _add_load(tmp_path, _drop("A", 9, 11, "x_d"), _drop("A", 0, 3, "x_e"))
    target = _alternates_target()
    assert apply_alternate_adds(patches, target.peripherals) == 2
    assert next(p for p in target.peripherals if p.name == "A").alternates == [
        AlternateDesc(pin=0, af=3, signal="x_e"),
        AlternateDesc(pin=1, af=2, signal="x_a"),
        AlternateDesc(pin=9, af=5, signal="x_c"),
        AlternateDesc(pin=9, af=11, signal="x_d"),
        AlternateDesc(pin=9, af=13, signal="x_b"),
    ]


@pytest.mark.parametrize(
    "entry",
    [_drop("A", 9, 13, "x_b"), _drop("NOPE", 1, 2, "x_a"), _drop("B", 1, 2, "x_a")],
)
def test_alternates_add_of_a_listed_entry_or_an_absent_port_is_an_error(
    tmp_path: Path, entry: str
) -> None:
    patches = _add_load(tmp_path, entry)
    target = _alternates_target()
    before = copy.deepcopy(target.peripherals)
    with pytest.raises(DescriptionError) as excinfo:
        apply_alternate_adds(patches, target.peripherals)
    assert excinfo.value.key == "alternates.add[0]"
    assert target.peripherals == before


def test_alternates_add_of_one_entry_twice_changes_nothing(tmp_path: Path) -> None:
    patches = _add_load(tmp_path, _drop("A", 4, 11, "x_f"), _drop("A", 4, 11, "x_f"))
    target = _alternates_target()
    before = copy.deepcopy(target.peripherals)
    with pytest.raises(DescriptionError) as excinfo:
        apply_alternate_adds(patches, target.peripherals)
    assert excinfo.value.key == "alternates.add[1]"
    assert target.peripherals == before


def test_alternates_add_on_a_pin_the_port_does_not_bond_is_an_error(tmp_path: Path) -> None:
    patches = _add_load(tmp_path, _drop("A", 4, 11, "x_f"))
    target = _alternates_target()
    port = next(p for p in target.peripherals if p.name == "A")
    port.bonded = 0xFFFF & ~(1 << 4)
    with pytest.raises(DescriptionError) as excinfo:
        apply_alternate_adds(patches, target.peripherals)
    assert excinfo.value.key == "alternates.add[0]"
    port.bonded = 1 << 4
    assert apply_alternate_adds(patches, target.peripherals) == 1


def test_alternates_add_without_a_source_is_an_error(tmp_path: Path) -> None:
    path = _add_patch(tmp_path, _drop("A", 4, 11, "x_f", source=""))
    with pytest.raises(DescriptionError) as excinfo:
        load_patches([path], part="TOY1", svd_name="synthetic.svd")
    assert excinfo.value.key == "alternates.add[0].source"


@pytest.mark.parametrize(
    ("pin", "af", "key"),
    [(16, 2, "pin"), (-1, 2, "pin"), (1, 16, "af"), (1, -1, "af")],
)
def test_alternates_add_pin_and_af_are_four_bit(
    tmp_path: Path, pin: int, af: int, key: str
) -> None:
    path = _add_patch(tmp_path, _drop("A", pin, af, "x_f"))
    with pytest.raises(DescriptionError) as excinfo:
        load_patches([path], part="TOY1", svd_name="synthetic.svd")
    assert excinfo.value.key == f"alternates.add[0].{key}"


def test_alternates_drop_and_add_in_one_patch_load(tmp_path: Path) -> None:
    path = _write_patch(
        tmp_path,
        f"""
    format = 1
    [match]
    parts = ["TOY*"]
    [alternates]
    drop = [{_drop("A", 9, 13, "x_b")}]
    add = [{_drop("A", 9, 13, "x_g")}]
    """,
    )
    target = _alternates_target()
    patches = load_patches([path], part="TOY1", svd_name="synthetic.svd")
    assert apply_alternate_drops(patches, target.peripherals) == 1
    assert apply_alternate_adds(patches, target.peripherals) == 1
    assert AlternateDesc(pin=9, af=13, signal="x_g") in (
        next(p for p in target.peripherals if p.name == "A").alternates or []
    )


def _alternates_table_patch(tmp_path: Path, body: str) -> Path:
    return _write_patch(
        tmp_path,
        f"""
    format = 1
    [match]
    parts = ["TOY*"]
    [alternates]
    {body}
    """,
    )


def test_alternates_table_without_a_list_is_an_error(tmp_path: Path) -> None:
    path = _alternates_table_patch(tmp_path, "")
    with pytest.raises(DescriptionError) as excinfo:
        load_patches([path], part="TOY1", svd_name="synthetic.svd")
    assert excinfo.value.key == "alternates"


@pytest.mark.parametrize("list_name", ["drop", "add"])
def test_alternates_table_with_one_list_loads(tmp_path: Path, list_name: str) -> None:
    path = _alternates_table_patch(tmp_path, f"{list_name} = []")
    assert len(load_patches([path], part="TOY1", svd_name="synthetic.svd")) == 1


@pytest.mark.parametrize("signal", ["LPGPIO1_P0", "", "lpgpio1-p0", "x a"])
def test_alternates_add_signal_is_lower_case_and_not_empty(tmp_path: Path, signal: str) -> None:
    path = _add_patch(tmp_path, _drop("A", 4, 11, signal))
    with pytest.raises(DescriptionError) as excinfo:
        load_patches([path], part="TOY1", svd_name="synthetic.svd")
    assert excinfo.value.key == "alternates.add[0].signal"


def _field_drop_patch(tmp_path: Path, *rules: str) -> Path:
    text = """
format = 1
[match]
parts = ["TOY*"]
[aliases]
prefix = "SEC_"
offset = 0x10000000
"""
    for rule in rules:
        text += f"\n[[fields]]\n{rule}\n"
    return _write_patch(tmp_path, text)


_DROP_EN = 'instances = ["D"]\nregisters = ["CR"]\nfields = ["EN"]\ndrop = true\nsource = "probe"'


def _drop_error(tmp_path: Path, *rules: str) -> DescriptionError:
    path = _field_drop_patch(tmp_path, *rules)
    target = _synthetic_target()
    before = copy.deepcopy(target)
    with pytest.raises(DescriptionError) as excinfo:
        apply_patches(load_patches([path], part="TOY1", svd_name="synthetic.svd"), target)
    assert target == before
    assert excinfo.value.file == str(path)
    return excinfo.value


def test_a_field_drop_removes_the_field_from_the_peripheral_and_its_aliases(
    tmp_path: Path,
) -> None:
    target = _synthetic_target()
    path = _field_drop_patch(tmp_path, _DROP_EN)
    report = apply_patches(load_patches([path], part="TOY1", svd_name="synthetic.svd"), target)
    assert report.fields_dropped == 1
    assert report.fields_touched == 0
    for name in ("D", "SEC_D"):
        register = target_peripheral(target, name).registers[0]
        assert register.name == "CR"
        assert register.fields == []
    a = target_peripheral(target, "A")
    assert [f.name for f in next(r for r in a.registers if r.name == "SR").fields] == ["F", "R"]


def test_a_field_drop_by_ip_drops_each_base_peripheral_once_and_its_aliases(
    tmp_path: Path,
) -> None:
    target = _synthetic_target()
    path = _field_drop_patch(tmp_path, _DROP_EN.replace('instances = ["D"]', 'ip = "D"'))
    report = apply_patches(load_patches([path], part="TOY1", svd_name="synthetic.svd"), target)
    assert report.fields_dropped == 1
    for name in ("D", "SEC_D"):
        assert target_peripheral(target, name).registers[0].fields == []


_PATCH_EN = (
    'instances = ["D"]\nregisters = ["CR"]\nfields = ["EN"]\nsource = "probe"\n'
    'width = 3\non_write = "zero_to_clear"\non_read = "clear"\nacc = "read_only"'
)


@pytest.mark.parametrize("selector", ['instances = ["D"]', 'ip = "D"'])
def test_a_field_patch_applies_to_the_peripheral_and_its_aliases_alike(
    tmp_path: Path, selector: str
) -> None:
    target = _synthetic_target()
    path = _field_drop_patch(tmp_path, _PATCH_EN.replace('instances = ["D"]', selector))
    report = apply_patches(load_patches([path], part="TOY1", svd_name="synthetic.svd"), target)
    assert report.fields_touched == 8
    base = target_peripheral(target, "D")
    alias = target_peripheral(target, "SEC_D")
    patched = base.registers[0].fields[0]
    assert (patched.width, patched.on_write.value, patched.on_read.value, patched.acc.value) == (
        3,
        "zero_to_clear",
        "clear",
        "read_only",
    )
    assert alias.registers == base.registers


def test_a_field_patch_refuses_an_alias_instance(tmp_path: Path) -> None:
    error = _drop_error(tmp_path, _PATCH_EN.replace('["D"]', '["SEC_D"]'))
    assert error.key == "fields[0].instances"


@pytest.mark.parametrize(
    ("rule", "key"),
    [
        (_DROP_EN.replace('["CR"]', '["NOPE"]'), "fields[0].registers"),
        (_DROP_EN.replace('["EN"]', '["NOPE"]'), "fields[0].fields"),
        (_DROP_EN.replace('["D"]', '["SEC_D"]'), "fields[0].instances"),
        (_DROP_EN.replace('"probe"', '""'), "fields[0].source"),
        (_DROP_EN + '\non_write = "modify"', "fields[0].drop"),
        (_DROP_EN + "\nwidth = 2", "fields[0].drop"),
        (_DROP_EN + '\non_read = "clear"', "fields[0].drop"),
    ],
)
def test_a_field_drop_refuses_a_bad_rule(tmp_path: Path, rule: str, key: str) -> None:
    assert _drop_error(tmp_path, rule).key == key


def test_a_field_dropped_twice_is_an_error(tmp_path: Path) -> None:
    error = _drop_error(tmp_path, _DROP_EN, _DROP_EN)
    assert error.key == "fields[1].fields"
    assert "earlier" in error.expected
    assert _drop_error(tmp_path, _DROP_EN.replace('["EN"]', '["EN", "EN"]')).key == (
        "fields[0].fields"
    )


def test_a_rule_naming_a_dropped_field_is_an_error(tmp_path: Path) -> None:
    later = 'instances = ["D"]\nregisters = ["CR"]\nfields = ["EN"]\non_write = "modify"\n'
    later += 'source = "probe"'
    assert _drop_error(tmp_path, _DROP_EN, later).key == "fields[1].fields"


_RENAME_EN = 'instances = ["D"]\nregisters = ["CR"]\nrename = { EN = "ENABLE" }\nsource = "probe"'
_RENAME_F = 'instances = ["A"]\nregisters = ["SR"]\nrename = { F = "FLAG" }\nsource = "probe"'


def test_a_field_rename_renames_the_field_in_the_peripheral_and_its_aliases(
    tmp_path: Path,
) -> None:
    target = _synthetic_target()
    path = _field_drop_patch(tmp_path, _RENAME_EN)
    report = apply_patches(load_patches([path], part="TOY1", svd_name="synthetic.svd"), target)
    assert report.fields_renamed == 1
    assert report.fields_touched == 0
    assert report.fields_dropped == 0
    for name in ("D", "SEC_D"):
        register = target_peripheral(target, name).registers[0]
        assert [f.name for f in register.fields] == ["ENABLE"]
    a = target_peripheral(target, "A")
    assert [f.name for f in next(r for r in a.registers if r.name == "SR").fields] == ["F", "R"]


def test_a_field_rename_keeps_the_bits_of_the_field(tmp_path: Path) -> None:
    before = _synthetic_target()
    after = _synthetic_target()
    path = _field_drop_patch(tmp_path, _RENAME_F)
    apply_patches(load_patches([path], part="TOY1", svd_name="synthetic.svd"), after)
    old = next(r for r in target_peripheral(before, "A").registers if r.name == "SR")
    new = next(r for r in target_peripheral(after, "A").registers if r.name == "SR")
    assert [(f.name, f.lsb, f.width, f.acc, f.on_write, f.on_read) for f in new.fields] == [
        ("FLAG" if f.name == "F" else f.name, f.lsb, f.width, f.acc, f.on_write, f.on_read)
        for f in old.fields
    ]


def test_a_field_rename_by_ip_renames_each_base_peripheral_once_and_its_aliases(
    tmp_path: Path,
) -> None:
    target = _synthetic_target()
    path = _field_drop_patch(tmp_path, _RENAME_EN.replace('instances = ["D"]', 'ip = "D"'))
    report = apply_patches(load_patches([path], part="TOY1", svd_name="synthetic.svd"), target)
    assert report.fields_renamed == 1
    for name in ("D", "SEC_D"):
        assert target_peripheral(target, name).registers[0].fields[0].name == "ENABLE"


@pytest.mark.parametrize(
    ("rule", "key"),
    [
        (_RENAME_EN.replace('["CR"]', '["NOPE"]'), "fields[0].registers"),
        (_RENAME_EN.replace("EN =", "NOPE ="), "fields[0].rename.NOPE"),
        (_RENAME_F.replace('"FLAG"', '"R"'), "fields[0].rename.F"),
        (_RENAME_F.replace('"FLAG"', '"F"'), "fields[0].rename.F"),
        (_RENAME_EN.replace('["D"]', '["SEC_D"]'), "fields[0].instances"),
        (_RENAME_EN.replace('"probe"', '""'), "fields[0].source"),
        (_RENAME_EN.replace('rename = { EN = "ENABLE" }', "rename = {}"), "fields[0].rename"),
        (_RENAME_EN + '\nfields = ["EN"]', "fields[0].rename"),
        (_RENAME_EN + "\ndrop = true", "fields[0].rename"),
        (_RENAME_EN + "\nwidth = 2", "fields[0].rename"),
        (_RENAME_EN + '\non_write = "modify"', "fields[0].rename"),
        (_RENAME_EN + '\non_read = "clear"', "fields[0].rename"),
    ],
)
def test_a_field_rename_refuses_a_bad_rule(tmp_path: Path, rule: str, key: str) -> None:
    assert _drop_error(tmp_path, rule).key == key


def test_a_rename_to_a_name_the_register_holds_is_a_clash(tmp_path: Path) -> None:
    error = _drop_error(tmp_path, _RENAME_F.replace('"FLAG"', '"R"'))
    assert "not R" in error.expected


def test_a_rename_after_another_rename_gives_a_clash(tmp_path: Path) -> None:
    both = _RENAME_F.replace('{ F = "FLAG" }', '{ F = "FLAG", R = "FLAG" }')
    assert _drop_error(tmp_path, both).key == "fields[0].rename.R"


def test_a_field_renamed_twice_is_an_error(tmp_path: Path) -> None:
    error = _drop_error(tmp_path, _RENAME_EN, _RENAME_EN)
    assert error.key == "fields[1].rename.EN"
    assert "earlier" in error.expected
    other = _RENAME_EN.replace("ENABLE", "ON")
    assert "earlier" in _drop_error(tmp_path, _RENAME_EN, other).expected


def test_a_rule_naming_the_old_spelling_after_a_rename_is_an_error(tmp_path: Path) -> None:
    later = 'instances = ["D"]\nregisters = ["CR"]\nfields = ["EN"]\non_write = "modify"\n'
    later += 'source = "probe"'
    assert _drop_error(tmp_path, _RENAME_EN, later).key == "fields[1].fields"


def test_a_rule_naming_the_new_spelling_after_a_rename_applies(tmp_path: Path) -> None:
    target = _synthetic_target()
    later = 'instances = ["D"]\nregisters = ["CR"]\nfields = ["ENABLE"]\non_write = "modify"\n'
    later += 'source = "probe"'
    path = _field_drop_patch(tmp_path, _RENAME_EN, later)
    report = apply_patches(load_patches([path], part="TOY1", svd_name="synthetic.svd"), target)
    assert (report.fields_renamed, report.fields_touched) == (1, 2)


def test_a_field_rename_expands_a_register_template_over_each(tmp_path: Path) -> None:
    target = _synthetic_target()
    rule = (
        'instances = ["B"]\nregisters = ["ARR{n}"]\nrename = { V = "VAL" }\n'
        'each = { n = [1, 2] }\nsource = "probe"'
    )
    path = _field_drop_patch(tmp_path, rule)
    report = apply_patches(load_patches([path], part="TOY1", svd_name="synthetic.svd"), target)
    assert report.fields_renamed == 2
    names = {
        register.name: [field.name for field in register.fields]
        for register in target_peripheral(target, "B").registers
        if register.name.startswith("ARR")
    }
    assert names == {"ARR0": ["V"], "ARR1": ["VAL"], "ARR2": ["VAL"], "ARR3": ["V"]}


def test_a_fields_rule_with_no_field_and_no_rename_is_an_error(tmp_path: Path) -> None:
    rule = 'instances = ["D"]\nregisters = ["CR"]\nfields = []\non_write = "modify"\nsource = "x"'
    assert _drop_error(tmp_path, rule).key == "fields[0].fields"


_ADD_X = (
    'instances = ["D"]\nregisters = ["CR"]\n'
    'add = { name = "X", lsb = 4, width = 2, acc = "read_write", reset = 3 }\nsource = "probe"'
)
_ADD_Y = (
    'instances = ["A"]\nregisters = ["SR"]\n'
    'add = { name = "Y", lsb = 4, width = 2, acc = "read_only", reset = 1 }\nsource = "probe"'
)


def _applied(tmp_path: Path, *rules: str) -> tuple[PatchTarget, PatchReport]:
    target = _synthetic_target()
    path = _field_drop_patch(tmp_path, *rules)
    report = apply_patches(load_patches([path], part="TOY1", svd_name="synthetic.svd"), target)
    return target, report


def test_a_field_add_puts_the_field_in_the_peripheral_and_its_aliases(tmp_path: Path) -> None:
    target, report = _applied(tmp_path, _ADD_X)
    assert report.fields_added == 1
    assert report.fields_touched == 0
    for name in ("D", "SEC_D"):
        register = target_peripheral(target, name).registers[0]
        assert [(f.name, f.lsb, f.width, f.acc) for f in register.fields] == [
            ("X", 4, 2, Access.READ_WRITE),
            ("EN", 0, 1, Access.READ_WRITE),
        ]
        assert (register.reset, register.reset_mask) == (0x30, 0xFFFFFFFF)
    d, sec_d = (target_peripheral(target, name).registers[0].fields for name in ("D", "SEC_D"))
    assert d[0] is not sec_d[0]


def test_a_field_add_sets_the_reset_bits_of_the_field_only(tmp_path: Path) -> None:
    target, _ = _applied(tmp_path, _ADD_Y)
    sr = next(r for r in target_peripheral(target, "A").registers if r.name == "SR")
    assert sr.reset == 0x14
    sr2 = next(r for r in target_peripheral(target, "A").registers if r.name == "SR2")
    assert sr2.reset == 0x4
    cleared = _ADD_Y.replace("lsb = 4, width = 2", "lsb = 2, width = 1").replace(
        "reset = 1", "reset = 0"
    )
    target, _ = _applied(tmp_path, cleared)
    sr = next(r for r in target_peripheral(target, "A").registers if r.name == "SR")
    assert sr.reset == 0


def test_a_field_add_marks_the_reset_bits_as_known(tmp_path: Path) -> None:
    target = _synthetic_target()
    register = next(r for r in target_peripheral(target, "A").registers if r.name == "SR")
    register.reset_mask = 0xF
    path = _field_drop_patch(tmp_path, _ADD_Y)
    apply_patches(load_patches([path], part="TOY1", svd_name="synthetic.svd"), target)
    sr = next(r for r in target_peripheral(target, "A").registers if r.name == "SR")
    assert sr.reset_mask == 0x3F


def test_a_field_add_by_ip_adds_to_each_base_peripheral_once_and_its_aliases(
    tmp_path: Path,
) -> None:
    target, report = _applied(tmp_path, _ADD_X.replace('instances = ["D"]', 'ip = "D"'))
    assert report.fields_added == 1
    for name in ("D", "SEC_D"):
        assert [f.name for f in target_peripheral(target, name).registers[0].fields] == ["X", "EN"]


def test_a_field_add_expands_a_register_template_over_each(tmp_path: Path) -> None:
    rule = (
        'instances = ["B"]\nregisters = ["ARR{n}"]\n'
        'add = { name = "W", lsb = 8, width = 1, acc = "read_write", reset = 1 }\n'
        'each = { n = [1, 2] }\nsource = "probe"'
    )
    target, report = _applied(tmp_path, rule)
    assert report.fields_added == 2
    names = {
        register.name: [field.name for field in register.fields]
        for register in target_peripheral(target, "B").registers
        if register.name.startswith("ARR")
    }
    assert names == {"ARR0": ["V"], "ARR1": ["W", "V"], "ARR2": ["W", "V"], "ARR3": ["V"]}


def test_a_rule_naming_the_added_field_applies(tmp_path: Path) -> None:
    later = 'instances = ["D"]\nregisters = ["CR"]\nfields = ["X"]\non_write = "modify"\n'
    later += 'source = "probe"'
    _, report = _applied(tmp_path, _ADD_X, later)
    assert (report.fields_added, report.fields_touched) == (1, 2)


@pytest.mark.parametrize(
    ("rule", "key"),
    [
        (_ADD_X.replace('["CR"]', '["NOPE"]'), "fields[0].registers"),
        (_ADD_X.replace('name = "X"', 'name = "EN"'), "fields[0].add.name"),
        (_ADD_X.replace("lsb = 4, width = 2", "lsb = 0, width = 2"), "fields[0].add.lsb"),
        (_ADD_Y.replace("lsb = 4, width = 2", "lsb = 0, width = 1"), "fields[0].add.lsb"),
        (_ADD_X.replace("lsb = 4, width = 2", "lsb = 31, width = 2"), "fields[0].add.width"),
        (_ADD_X.replace("reset = 3", "reset = 4"), "fields[0].add.reset"),
        (_ADD_X.replace('["D"]', '["SEC_D"]'), "fields[0].instances"),
        (_ADD_X.replace('"probe"', '""'), "fields[0].source"),
        (_ADD_X + '\nfields = ["EN"]', "fields[0].add"),
        (_ADD_X + "\ndrop = true", "fields[0].add"),
        (_ADD_X + '\nrename = { EN = "E" }', "fields[0].add"),
        (_ADD_X + "\nwidth = 2", "fields[0].add"),
        (_ADD_X + '\non_write = "modify"', "fields[0].add"),
        (_ADD_X + '\non_read = "clear"', "fields[0].add"),
    ],
)
def test_a_field_add_refuses_a_bad_rule(tmp_path: Path, rule: str, key: str) -> None:
    assert _drop_error(tmp_path, rule).key == key


def test_a_field_added_twice_is_an_error(tmp_path: Path) -> None:
    error = _drop_error(tmp_path, _ADD_X, _ADD_X)
    assert error.key == "fields[1].add.name"
    assert "earlier" in error.expected
    elsewhere = _ADD_X.replace("lsb = 4", "lsb = 8")
    assert "earlier" in _drop_error(tmp_path, _ADD_X, elsewhere).expected


def test_a_field_added_over_an_added_field_is_an_overlap(tmp_path: Path) -> None:
    over = _ADD_X.replace('name = "X"', 'name = "Z"').replace("lsb = 4", "lsb = 5")
    assert _drop_error(tmp_path, _ADD_X, over).key == "fields[1].add.lsb"


H5_PATCHES = Path(__file__).parents[4] / "python" / "popcorn" / "stm32" / "description" / "patches"


@pytest.mark.parametrize(
    ("part", "value"),
    [
        ("STM32H573AIIx", 0x2D30EDF8),
        ("STM32H563ZITx", 0x2D30EDF8),
        ("STM32H562RGTx", 0x2D30EDF8),
        ("STM32H533RETx", 0x2D30EDD8),
        ("STM32H523CEUx", 0x2D30EDD8),
        ("STM32H543VGTx", 0x2D30EDD8),
        ("STM32H553RGTx", 0x2D30EDD8),
    ],
)
def test_every_rm0481_part_gets_one_optsr_delivery_value(part: str, value: int) -> None:
    assert _optsr_resets(part) == [value]


def test_the_h503_gets_no_rm0481_optsr_delivery_value() -> None:
    assert _optsr_resets("STM32H503CBTx") == []


def _optsr_resets(part: str) -> list[int]:
    patches = load_patches(sorted(H5_PATCHES.glob("*.toml")), part=part, svd_name="STM32H573.svd")
    return [
        rule.reset
        for loaded in patches
        for rule in loaded.patch.resets or []
        if rule.register == "FLASH_OPTSR_CUR"
    ]


@pytest.mark.parametrize(
    ("change", "value"),
    [
        ('on_write = "one_to_clear"', ("one_to_clear", "none", 8)),
        ('on_read = "clear"', ("modify", "clear", 8)),
        ("width = 4", ("modify", "none", 4)),
    ],
    ids=["on_write", "on_read", "width"],
)
def test_a_fields_rule_on_one_element_of_a_dim_register_leaves_its_siblings(
    tmp_path: Path, change: str, value: tuple[str, str, int]
) -> None:
    target, report = _applied(
        tmp_path,
        f'instances = ["B"]\nregisters = ["ARR1"]\nfields = ["V"]\n{change}\nsource = "probe"',
    )
    assert report.fields_touched == 1
    effects = {
        register.name: (field.on_write.value, field.on_read.value, field.width)
        for register in target_peripheral(target, "B").registers
        if register.name.startswith("ARR")
        for field in register.fields
    }
    untouched = ("modify", "none", 8)
    assert effects == {"ARR0": untouched, "ARR1": value, "ARR2": untouched, "ARR3": untouched}


_ACC_EN = (
    'instances = ["D"]\nregisters = ["CR"]\nfields = ["EN"]\nacc = "read_only"\nsource = "probe"'
)


def test_an_acc_rule_sets_the_access_of_its_fields(tmp_path: Path) -> None:
    target = _synthetic_target()
    path = _field_drop_patch(tmp_path, _ACC_EN)
    report = apply_patches(load_patches([path], part="TOY1", svd_name="synthetic.svd"), target)
    assert report.fields_touched == 2
    for name in ("D", "SEC_D"):
        [field] = target_peripheral(target, name).registers[0].fields
        assert field.name == "EN"
        assert field.acc == Access.READ_ONLY


@pytest.mark.parametrize(
    ("rules", "key"),
    [
        ((_ACC_EN, _ACC_EN), "fields[1].acc"),
        ((_DROP_EN + '\nacc = "read_only"',), "fields[0].drop"),
        ((_RENAME_EN + '\nacc = "read_only"',), "fields[0].rename"),
        ((_ADD_X + '\nacc = "read_only"',), "fields[0].add"),
    ],
)
def test_an_acc_rule_refuses_a_second_patch_and_a_drop_rename_or_add(
    tmp_path: Path, rules: tuple[str, ...], key: str
) -> None:
    assert _drop_error(tmp_path, *rules).key == key


_TWO_FAULT_RULES = {"patch": _PATCH_EN, "drop": _DROP_EN, "rename": _RENAME_EN, "add": _ADD_X}
_NOT_ALIAS = ("fields[0].instances", "a peripheral that is not an alias, not SEC_D")
_NO_REGISTER = ("fields[0].registers", "a register named NOPE in D")


@pytest.mark.parametrize("kind", list(_TWO_FAULT_RULES))
@pytest.mark.parametrize(
    ("instances", "bad_register", "raised"),
    [
        ('["D", "SEC_D"]', True, _NO_REGISTER),
        ('["SEC_D", "D"]', True, _NOT_ALIAS),
        ('["D", "SEC_D"]', False, _NOT_ALIAS),
    ],
    ids=["bad-then-alias", "alias-then-bad", "good-then-alias"],
)
def test_a_rule_with_two_faults_raises_the_first_target_s_error(
    tmp_path: Path, kind: str, instances: str, bad_register: bool, raised: tuple[str, str]
) -> None:
    rule = _TWO_FAULT_RULES[kind].replace('instances = ["D"]', f"instances = {instances}")
    if bad_register:
        rule = rule.replace('["CR"]', '["NOPE"]')
    error = _drop_error(tmp_path, rule)
    assert (error.key, error.expected) == raised
