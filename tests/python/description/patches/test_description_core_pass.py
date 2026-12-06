"""The core pass over a synthetic core SVD: reset default, patches, prefix stripping, validators."""

from pathlib import Path

import pytest
from popcorn.stm32.description import _builder, _sources
from popcorn.stm32.description._cache import cache_key
from popcorn.stm32.description._core_peripherals import (
    CORE_SVD,
    CoreSources,
    build_core_peripherals,
    find_core_svd,
    part_cpu,
    registers_without_mask,
    validate_core_peripherals,
)
from popcorn.stm32.description._errors import DescriptionError, MissingSource
from popcorn.stm32.description._model import (
    Access,
    FieldDesc,
    PeripheralDesc,
    ReadEffect,
    RegisterDesc,
    WriteEffect,
)
from popcorn.stm32.description._sources import (
    SearchPaths,
    Sources,
    builder_digest,
    compute_source_digests,
    find_sources,
    pin_data_sources,
)

from ..conftest import require_pin_data

DATA_DIR = Path(__file__).parents[4] / "tests" / "data" / "stm32"
core_sources = _sources._core_sources  # pyright: ignore[reportPrivateUsage]
core_files = _sources._core_files  # pyright: ignore[reportPrivateUsage]


def _register(name: str, offset: int, mask: str | None = None) -> str:
    reset_mask = f"<resetMask>{mask}</resetMask>" if mask is not None else ""
    return (
        f"<register><name>{name}</name><addressOffset>{offset:#x}</addressOffset>{reset_mask}"
        "<fields><field><name>V</name><bitOffset>0</bitOffset><bitWidth>32</bitWidth></field>"
        "</fields></register>"
    )


def _svd(cpu: str, peripherals: str, *, device_mask: bool = True) -> str:
    mask = "<resetMask>0xFFFFFFFF</resetMask>" if device_mask else ""
    return (
        '<?xml version="1.0" encoding="utf-8"?><device schemaVersion="1.3"><name>CORE</name>'
        f"<cpu><name>{cpu}</name><revision>r1p0</revision></cpu>"
        "<addressUnitBits>8</addressUnitBits><width>32</width><size>32</size>"
        f"<resetValue>0</resetValue>{mask}"
        f"<peripherals>{peripherals}</peripherals></device>"
    )


def _peripheral(name: str, base: int, size: int, registers: str) -> str:
    return (
        f"<peripheral><name>{name}</name><baseAddress>{base:#x}</baseAddress>"
        f"<addressBlock><offset>0</offset><size>{size:#x}</size><usage>registers</usage>"
        f"</addressBlock><registers>{registers}</registers></peripheral>"
    )


ST_SVD = _svd(
    "CM33",
    _peripheral(
        "NVIC", 0xE000E004, 0x1000, _register("NVIC_ICTR", 0x0) + _register("NVIC_ISER0", 0xFC)
    )
    + _peripheral("SYST", 0xE000E010, 0x40, _register("SYST_CSR", 0x0) + _register("SYST_RVR", 4)),
)

TRACE_SVD = _svd(
    "CM33",
    _peripheral(
        "ITM",
        0xE0000000,
        0x100,
        _register("TCR", 0x0, "0x0") + _register("ITM_STIM0", 0x4, "0xFFFFFFFF"),
    ),
    device_mask=False,
)

SPLIT_PATCH = """format = 1
[match]
parts = ["CM33"]
svd = ["Cortex-M33.svd"]

[[peripheral_splits]]
peripheral = "NVIC"
source = "DDI0553B D1.1"
drop_rest = true
[[peripheral_splits.parts]]
name = "ICB"
base = 0xE000E000
size = 0x60
[[peripheral_splits.parts]]
name = "NVIC"
base = 0xE000E100
size = 0x400

[[resets]]
peripheral = "SYST"
register = "SYST_CSR"
reset = 0x4
reset_mask = 0x7
source = "DDI0553B D1.2.239"
"""


def _files(tmp_path: Path, patch: str = SPLIT_PATCH) -> CoreSources:
    svd = tmp_path / "Cortex-M33.svd"
    svd.write_text(ST_SVD, encoding="utf-8")
    trace = tmp_path / "trace.svd"
    trace.write_text(TRACE_SVD, encoding="utf-8")
    patch_file = tmp_path / "CM33_patches.toml"
    patch_file.write_text(patch, encoding="utf-8")
    return CoreSources(svd=svd, trace=trace, patches=[patch_file])


def _by_name(peripherals: list[PeripheralDesc]) -> dict[str, PeripheralDesc]:
    return {p.name: p for p in peripherals}


def test_the_pass_wraps_splits_sorts_and_strips_the_st_prefixes(tmp_path: Path) -> None:
    result = build_core_peripherals("CM33", _files(tmp_path))
    assert [(p.name, p.base) for p in result] == [
        ("ITM", 0xE0000000),
        ("ICB", 0xE000E000),
        ("SYST", 0xE000E010),
        ("NVIC", 0xE000E100),
    ]
    named = _by_name(result)
    assert all(p.ip == p.name and p.ip_version == "" for p in result)
    assert all(p.irqs == [] and p.cross_rules == [] for p in result)
    assert [(r.name, r.offset, r.aliases) for r in named["NVIC"].registers] == [
        ("ISER0", 0, ["NVIC_ISER0"])
    ]
    assert [(r.name, r.offset) for r in named["ICB"].registers] == [("NVIC_ICTR", 4)]
    assert [r.name for r in named["SYST"].registers] == ["CSR", "RVR"]


def test_an_st_register_no_rule_resets_has_reset_zero_and_mask_zero(tmp_path: Path) -> None:
    named = _by_name(build_core_peripherals("CM33", _files(tmp_path)))
    unknown = [r for p in ("NVIC", "ICB") for r in named[p].registers] + [
        named["SYST"].registers[1]
    ]
    assert [(r.reset, r.reset_mask) for r in unknown] == [(0, 0)] * 3


def test_a_reset_rule_sets_its_mask_and_the_authored_svd_keeps_its_masks(tmp_path: Path) -> None:
    named = _by_name(build_core_peripherals("CM33", _files(tmp_path)))
    csr = named["SYST"].registers[0]
    assert (csr.reset, csr.reset_mask) == (4, 7)
    itm = {r.name: r for r in named["ITM"].registers}
    assert (itm["TCR"].reset_mask, itm["ITM_STIM0"].reset_mask) == (0, 0xFFFFFFFF)


def test_the_authored_registers_keep_the_manual_spelling(tmp_path: Path) -> None:
    named = _by_name(build_core_peripherals("CM33", _files(tmp_path)))
    assert [r.name for r in named["ITM"].registers] == ["TCR", "ITM_STIM0"]
    assert all(r.aliases is None for r in named["ITM"].registers)


def test_an_authored_register_with_no_reset_mask_is_refused(tmp_path: Path) -> None:
    files = _files(tmp_path)
    assert files.trace is not None
    files.trace.write_text(
        _svd("CM33", _peripheral("ITM", 0xE0000000, 0x100, _register("TCR", 0)), device_mask=False),
        encoding="utf-8",
    )
    assert registers_without_mask(files.trace) == ["ITM.TCR"]
    with pytest.raises(DescriptionError) as excinfo:
        build_core_peripherals("CM33", files)
    assert (excinfo.value.key, excinfo.value.expected) == ("ITM.TCR", "a resetMask")


def test_a_reset_mask_of_the_device_or_peripheral_counts_as_explicit(tmp_path: Path) -> None:
    path = tmp_path / "a.svd"
    path.write_text(_svd("CM33", _peripheral("X", 0, 0x10, _register("R", 0))), encoding="utf-8")
    assert registers_without_mask(path) == []
    no_device = _svd("CM33", _peripheral("X", 0, 0x10, _register("R", 0)), device_mask=False)
    path.write_text(no_device, encoding="utf-8")
    assert registers_without_mask(path) == ["X.R"]
    in_peripheral = no_device.replace("<registers>", "<resetMask>0x0</resetMask><registers>", 1)
    path.write_text(in_peripheral, encoding="utf-8")
    assert registers_without_mask(path) == []


def test_a_vendor_patch_file_is_not_applied_by_the_core_pass(tmp_path: Path) -> None:
    vendor = (
        'format = 1\n[match]\nparts = ["STM32U5*"]\n[[peripheral_merges]]\ninto = "NOSUCH"\n'
        'peripherals = ["NVIC"]\nsize = 0x10\nsource = "x"\n'
    )
    files = _files(tmp_path, SPLIT_PATCH)
    other = tmp_path / "vendor.toml"
    other.write_text(vendor, encoding="utf-8")
    both = CoreSources(svd=files.svd, trace=files.trace, patches=[*files.patches, other])
    assert build_core_peripherals("CM33", both) == build_core_peripherals("CM33", files)


def test_the_core_patch_directory_is_the_package_core_directory(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    (tmp_path / "CM33_patches.toml").write_text(SPLIT_PATCH, encoding="utf-8")
    (tmp_path / "Cortex-M-trace-CM33.svd").write_text(TRACE_SVD, encoding="utf-8")
    monkeypatch.setattr(_sources, "_CORE_DIR", tmp_path)
    assert core_files() == [tmp_path / "CM33_patches.toml"]
    svd_dir = tmp_path / "svd"
    (svd_dir / "Core").mkdir(parents=True)
    (svd_dir / "Core" / "Cortex-M33.svd").write_text(ST_SVD, encoding="utf-8")
    part = tmp_path / "part.svd"
    part.write_text(_svd("CM33", ""), encoding="utf-8")
    monkeypatch.setattr(_sources, "ENABLED", frozenset({"CM33"}))
    svd, trace, patches = core_sources(part, [svd_dir])
    assert (svd, trace, patches) == (
        svd_dir / "Core" / "Cortex-M33.svd",
        tmp_path / "Cortex-M-trace-CM33.svd",
        [tmp_path / "CM33_patches.toml"],
    )


def test_no_core_is_enabled_and_a_part_gets_no_core_files(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    monkeypatch.setattr(_sources, "ENABLED", frozenset[str]())
    part = tmp_path / "part.svd"
    part.write_text(_svd("CM33", ""), encoding="utf-8")
    assert core_sources(part, [tmp_path]) == (None, None, [])
    part.write_text("<device></device>", encoding="utf-8")
    assert core_sources(part, [tmp_path]) == (None, None, [])


def test_a_core_outside_the_enabled_set_gets_no_core_files(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    part = tmp_path / "part.svd"
    part.write_text(_svd("CM7", ""), encoding="utf-8")
    monkeypatch.setattr(_sources, "ENABLED", frozenset({"CM33"}))
    assert core_sources(part, [tmp_path]) == (None, None, [])


def test_a_core_with_no_table_entry_gives_an_empty_list(tmp_path: Path) -> None:
    assert build_core_peripherals("CM7", _files(tmp_path)) == []
    assert set(CORE_SVD) == {"CM33", "CM4", "CM3"}


def test_a_core_patch_with_a_table_other_than_peripherals_is_refused(tmp_path: Path) -> None:
    patch = 'format = 1\n[match]\nparts = ["CM33"]\n[core]\nmpu = true\nsource = "x"\n'
    with pytest.raises(DescriptionError) as excinfo:
        build_core_peripherals("CM33", _files(tmp_path, patch))
    assert (excinfo.value.key, excinfo.value.expected) == ("core", "no table in a core patch")


def test_part_cpu_reads_the_cpu_name_of_a_part_svd(tmp_path: Path) -> None:
    path = tmp_path / "part.svd"
    path.write_text(_svd("CM4", ""), encoding="utf-8")
    assert part_cpu(path) == "CM4"
    path.write_text("<device></device>", encoding="utf-8")
    assert part_cpu(path) is None


def test_the_core_svd_is_found_in_the_first_directory_that_holds_it(tmp_path: Path) -> None:
    first, second = tmp_path / "a", tmp_path / "b"
    for directory in (first, second):
        (directory / "Core").mkdir(parents=True)
    (second / "Core" / "Cortex-M33.svd").write_text("second")
    assert find_core_svd("CM33", [first, second]) == second / "Core" / "Cortex-M33.svd"
    (first / "Core" / "Cortex-M33.svd").write_text("first")
    assert find_core_svd("CM33", [first, second]) == first / "Core" / "Cortex-M33.svd"


def test_a_missing_core_svd_names_the_path_under_the_first_directory(tmp_path: Path) -> None:
    with pytest.raises(MissingSource) as excinfo:
        find_core_svd("CM4", [tmp_path])
    assert str(tmp_path / "Core" / "Cortex-M4.svd") in str(excinfo.value.path)


def _desc(name: str, base: int, size: int, registers: list[RegisterDesc]) -> PeripheralDesc:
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


def _reg(
    name: str,
    offset: int,
    width: int = 32,
    fields: list[tuple[int, int]] | None = None,
    alternate_of: str | None = None,
) -> RegisterDesc:
    return RegisterDesc(
        name=name,
        offset=offset,
        width=width,
        reset=0,
        reset_mask=0,
        acc=Access.READ_WRITE,
        alternate_of=alternate_of,
        fields=[
            FieldDesc(
                name=f"F{lsb}",
                lsb=lsb,
                width=bits,
                acc=Access.READ_WRITE,
                on_write=WriteEffect.MODIFY,
                on_read=ReadEffect.NONE,
            )
            for lsb, bits in (fields or [])
        ],
    )


def test_two_peripherals_of_one_name_are_refused() -> None:
    with pytest.raises(DescriptionError) as excinfo:
        validate_core_peripherals([_desc("A", 0, 0x10, []), _desc("A", 0x100, 0x10, [])], file="f")
    assert excinfo.value.key == "A"


def test_a_register_past_the_peripheral_size_is_refused() -> None:
    with pytest.raises(DescriptionError) as excinfo:
        validate_core_peripherals([_desc("A", 0, 0x10, [_reg("R", 0xE)])], file="f")
    assert excinfo.value.key == "A.R"


def test_fields_covering_a_bit_twice_or_past_the_width_are_refused() -> None:
    for fields in ([(0, 8), (4, 8)], [(28, 8)]):
        with pytest.raises(DescriptionError):
            validate_core_peripherals(
                [_desc("A", 0, 0x10, [_reg("R", 0, fields=fields)])], file="f"
            )


def test_two_registers_of_one_peripheral_overlap_only_through_alternate_of() -> None:
    with pytest.raises(DescriptionError) as excinfo:
        validate_core_peripherals([_desc("A", 0, 0x10, [_reg("R", 0), _reg("S", 2, 16)])], file="f")
    assert excinfo.value.key == "A.S"
    validate_core_peripherals(
        [_desc("A", 0, 0x10, [_reg("R", 0), _reg("S", 0, alternate_of="R")])], file="f"
    )
    validate_core_peripherals(
        [
            _desc(
                "A",
                0,
                0x10,
                [_reg("R", 0), _reg("S", 0, alternate_of="R"), _reg("T", 0, alternate_of="R")],
            )
        ],
        file="f",
    )


def test_a_register_overlapping_a_register_of_another_peripheral_is_refused() -> None:
    with pytest.raises(DescriptionError) as excinfo:
        validate_core_peripherals(
            [
                _desc("A", 0x1000, 0x100, [_reg("R", 0)]),
                _desc("B", 0xFFE, 0x10, [_reg("S", 2)]),
            ],
            file="f",
        )
    assert excinfo.value.key == "B.S"


def test_peripheral_windows_nest_through_a_non_secure_bank() -> None:
    validate_core_peripherals(
        [
            _desc("A", 0x1000, 0x30000, [_reg("R", 0), _reg("R_NS", 0x20000)]),
            _desc("B", 0x21100, 0x100, [_reg("X", 0)]),
        ],
        file="f",
    )


def test_a_source_with_core_files_records_their_digests(tmp_path: Path) -> None:
    files = _files(tmp_path)
    base = {name: tmp_path / name for name in ("a.svd", "part.xml", "facts.toml")}
    for name, path in base.items():
        path.write_text(name)
    plain = Sources(
        part="P",
        svd=base["a.svd"],
        mcu_db=base["part.xml"],
        rzone=None,
        cmsis_header=None,
        patches=[],
    )
    assert not any(key.startswith("core") for key in compute_source_digests(plain))
    core = Sources(
        part="P",
        svd=base["a.svd"],
        mcu_db=base["part.xml"],
        rzone=None,
        cmsis_header=None,
        patches=[],
        core_svd=files.svd,
        core_trace=files.trace,
        core_patches=list(files.patches),
    )
    assert {k for k in compute_source_digests(core) if k.startswith("core")} == {
        "core_svd",
        "core_trace",
        "core_patch:CM33_patches.toml",
    }


def test_the_builder_builds_the_core_list_only_for_an_enabled_core(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    files = _files(tmp_path)
    sources = Sources(
        part="P",
        svd=files.svd,
        mcu_db=files.svd,
        rzone=None,
        cmsis_header=None,
        patches=[],
        core_svd=files.svd,
        core_trace=files.trace,
        core_patches=list(files.patches),
    )
    core_peripherals = _builder._core_peripherals  # pyright: ignore[reportPrivateUsage]
    monkeypatch.setattr(_builder, "ENABLED", frozenset[str]())
    assert core_peripherals("CM33", sources) == []
    monkeypatch.setattr(_builder, "ENABLED", frozenset({"CM33"}))
    assert [p.name for p in core_peripherals("CM33", sources)] == ["ITM", "ICB", "SYST", "NVIC"]
    assert core_peripherals("CM7", sources) == []
    bare = Sources(
        part="P", svd=files.svd, mcu_db=files.svd, rzone=None, cmsis_header=None, patches=[]
    )
    with pytest.raises(DescriptionError) as excinfo:
        core_peripherals("CM33", bare)
    assert excinfo.value.key == "core_svd"


@pytest.mark.parametrize("name", ["CM33_patches.toml", "Cortex-M-trace-CM33.svd"])
def test_the_builder_digest_and_the_cache_key_cover_the_core_files(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, name: str
) -> None:
    monkeypatch.setattr(_sources, "_CORE_DIR", tmp_path)
    empty = builder_digest()
    (tmp_path / name).write_text("one", encoding="utf-8")
    added = builder_digest()
    (tmp_path / name).write_text("two", encoding="utf-8")
    edited = builder_digest()
    assert len({empty, added, edited}) == 3
    keys = {cache_key("P", None, f"g {digest[:12]}", {}) for digest in (empty, added, edited)}
    assert len(keys) == 3
    (tmp_path / "ignored.txt").write_text("x", encoding="utf-8")
    assert builder_digest() == edited


def test_an_explicit_svd_needs_no_svd_directory_while_no_core_is_enabled(
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    monkeypatch.setattr(_sources, "ENABLED", frozenset[str]())
    search = SearchPaths(svd_dirs=[], cubemx_db=DATA_DIR / "db", cmsis_device_dirs=None)
    sources = find_sources(
        "STM32T001ABCx",
        cubemx_db=DATA_DIR / "db",
        svd=DATA_DIR / "svd" / "synthetic.svd",
        search=search,
    )
    assert (sources.core_svd, sources.core_trace, sources.core_patches) == (None, None, [])


def test_an_explicit_svd_of_a_shipped_build_needs_no_svd_directory_while_no_core_is_enabled(
    st_svd_u575: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    monkeypatch.setattr(_sources, "ENABLED", frozenset[str]())
    root = require_pin_data()
    search = SearchPaths(svd_dirs=[], cubemx_db=root, cmsis_device_dirs=None)
    sources = pin_data_sources("STM32U575QGIx", pin_data=root, svd=st_svd_u575, search=search)
    assert sources.core_svd is None


def test_an_explicit_svd_of_a_core_outside_the_enabled_set_needs_no_svd_directory(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    svd = tmp_path / "cm4.svd"
    svd.write_text(_svd("CM4", ""), encoding="utf-8")
    monkeypatch.setattr(_sources, "ENABLED", frozenset({"CM33"}))
    search = SearchPaths(svd_dirs=[], cubemx_db=DATA_DIR / "db", cmsis_device_dirs=None)
    sources = find_sources("STM32T001ABCx", cubemx_db=DATA_DIR / "db", svd=svd, search=search)
    assert (sources.core_svd, sources.core_trace, sources.core_patches) == (None, None, [])


def test_an_explicit_svd_of_a_shipped_build_of_a_core_outside_the_set_needs_no_svd_directory(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    monkeypatch.setattr(_sources, "ENABLED", frozenset({"CM33"}))
    root = require_pin_data()
    svd = tmp_path / "cm4.svd"
    svd.write_text(_svd("CM4", ""), encoding="utf-8")
    search = SearchPaths(svd_dirs=[], cubemx_db=root, cmsis_device_dirs=None)
    sources = pin_data_sources("STM32L476RETx", pin_data=root, svd=svd, search=search)
    assert sources.core_svd is None


_ADD_REGISTER = """
[[registers]]
peripheral = "SYST"
name = "NEW"
offset = 8
width = 32
reset = 0
acc = "read_write"
fields = [{{ name = "V", lsb = 0, width = 32 }}]
source = "DDI0553B"
{mask}
"""


def test_a_core_patch_register_with_no_reset_mask_is_refused_and_one_with_a_mask_is_kept(
    tmp_path: Path,
) -> None:
    with pytest.raises(DescriptionError) as excinfo:
        build_core_peripherals(
            "CM33", _files(tmp_path, SPLIT_PATCH + _ADD_REGISTER.format(mask=""))
        )
    assert (excinfo.value.key, excinfo.value.expected) == (
        "registers[0].reset_mask",
        "a reset_mask",
    )
    named = _by_name(
        build_core_peripherals(
            "CM33", _files(tmp_path, SPLIT_PATCH + _ADD_REGISTER.format(mask="reset_mask = 0"))
        )
    )
    added = next(r for r in named["SYST"].registers if r.name == "NEW")
    assert (added.reset, added.reset_mask) == (0, 0)


def test_an_enabled_core_with_no_trace_svd_is_a_missing_source(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    (tmp_path / "CM33_patches.toml").write_text(SPLIT_PATCH, encoding="utf-8")
    monkeypatch.setattr(_sources, "_CORE_DIR", tmp_path)
    svd_dir = tmp_path / "svd"
    (svd_dir / "Core").mkdir(parents=True)
    (svd_dir / "Core" / "Cortex-M33.svd").write_text(ST_SVD, encoding="utf-8")
    part = tmp_path / "part.svd"
    part.write_text(_svd("CM33", ""), encoding="utf-8")
    monkeypatch.setattr(_sources, "ENABLED", frozenset({"CM33"}))
    with pytest.raises(MissingSource) as excinfo:
        core_sources(part, [svd_dir])
    assert (excinfo.value.key, excinfo.value.path) == (
        "core_trace",
        tmp_path / "Cortex-M-trace-CM33.svd",
    )
