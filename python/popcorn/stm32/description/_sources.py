"""Source lookup: SVD, CubeMX db, rzone, GPIO modes, CMSIS header and patch files for a part."""

import difflib
import hashlib
import importlib.metadata
import os
import re
from collections import OrderedDict
from collections.abc import Mapping, Sequence
from dataclasses import dataclass, field
from pathlib import Path

from popcorn._errors import absent
from popcorn.stm32.description._core_peripherals import (
    ENABLED,
    find_core_svd,
    part_cpu,
)
from popcorn.stm32.description._cubemx import (
    DbPart,
    die_ips,
    expand_refname,
    gpio_modes_file_name,
    read_part,
    reference_rank,
    rzone_file_name,
)
from popcorn.stm32.description._errors import DescriptionError, MissingSource
from popcorn.stm32.description._layers import line_name
from popcorn.stm32.description._patches import (
    PartFact,
    cmsis_suffix,
    corrected_part,
    load_patches,
    part_facts,
    patch_contents,
    with_part_facts,
)

_PATCHES_DIR = Path(__file__).parent / "patches"
_CORE_DIR = Path(__file__).parent / "core"
_RZONE_FACTS_DIR = Path(__file__).parent / "rzone"

_CORE_SUFFIX_RE = re.compile(r"_CM[0-9][A-Za-z0-9]*$")
_VERSION_RE = re.compile(r"(\d+(?:\.\d+)*)$")


@dataclass(slots=True, frozen=True, kw_only=True)
class SearchPaths:
    svd_dirs: list[Path]
    cubemx_db: Path
    cmsis_device_dirs: list[Path] | None


@dataclass(slots=True, frozen=True, kw_only=True)
class Sources:
    """Files a description is built from. The memory map and core values come from `rzone`
    when set, else from `rzone_facts`, and the source digests record only the one read. Neither
    set is a DescriptionError at build time. `die_ip` maps each instance `mcu_db` does not list
    to the part file of the die reference that gives its IP identity, see die_ip_sources.
    `pad_reference` is the part file whose pin list gives the ADC channel pads, see
    pad_reference. `core_svd`, `core_trace` and `core_patches` are the ST core SVD, the authored
    trace SVD and the core patch files of the part's core, None and empty for a core outside
    `_core_peripherals.ENABLED`."""

    part: str
    svd: Path
    mcu_db: Path
    rzone: Path | None
    cmsis_header: Path | None
    patches: list[Path]
    gpio_modes: Path | None = None
    rzone_facts: Path | None = None
    die_ip: Mapping[str, Path] = field(default_factory=dict[str, Path])
    pad_reference: Path | None = None
    core_svd: Path | None = None
    core_trace: Path | None = None
    core_patches: list[Path] = field(default_factory=list[Path])


def _version_key(path: Path) -> tuple[int, ...]:
    match = _VERSION_RE.search(path.name)
    if not match:
        return ()
    return tuple(int(part) for part in match.group(1).split("."))


def _env_paths(name: str) -> list[Path] | None:
    value = os.environ.get(name)
    if not value:
        return None
    return [Path(p) for p in value.split(os.pathsep) if p]


def default_svd_dirs(st_root: Path | None = None) -> list[Path]:
    dirs: list[Path] = []
    home_st = st_root if st_root is not None else Path("~/st").expanduser()
    for clt_dir in sorted(home_st.glob("stm32cubeclt_*"), key=_version_key, reverse=True):
        candidate = clt_dir / "STMicroelectronics_CMSIS_SVD"
        if candidate.is_dir():
            dirs.append(candidate)
    for ide_dir in sorted(home_st.glob("stm32cubeide_*"), key=_version_key, reverse=True):
        plugin_glob = "plugins/com.st.stm32cube.ide.mcu.productdb.debug_*"
        for plugin_dir in sorted(ide_dir.glob(plugin_glob)):
            candidate = plugin_dir / "resources" / "cmsis" / "STMicroelectronics_CMSIS_SVD"
            if candidate.is_dir():
                dirs.append(candidate)
    return dirs


def default_search_paths() -> SearchPaths:
    """SearchPaths from POPCORN_STM32_SVD_DIRS/POPCORN_CUBEMX_DB/POPCORN_CMSIS_DEVICE_DIRS when
    set (os.pathsep lists), else the spec 04 default locations under the user's home."""
    svd_dirs = _env_paths("POPCORN_STM32_SVD_DIRS")
    if svd_dirs is None:
        svd_dirs = default_svd_dirs()
    cubemx_db_list = _env_paths("POPCORN_CUBEMX_DB")
    cubemx_db = cubemx_db_list[0] if cubemx_db_list else Path("~/STM32CubeMX/db").expanduser()
    cmsis_device_dirs = _env_paths("POPCORN_CMSIS_DEVICE_DIRS")
    return SearchPaths(svd_dirs=svd_dirs, cubemx_db=cubemx_db, cmsis_device_dirs=cmsis_device_dirs)


def match_refname(part: str, refnames: Sequence[str], *, file: str) -> str | None:
    """The one of @p refnames that @p part names: exact, then @p part read as a CPN matched
    against every RefName's 'x' wildcard positions, each 'x' matching any one character of
    @p part. None when none matches, DescriptionError listing every candidate when several do."""
    if part in refnames:
        return part
    candidates = [
        ref
        for ref in refnames
        if len(ref) == len(part) and all(r == "x" or r == p for r, p in zip(ref, part, strict=True))
    ]
    if len(candidates) > 1:
        raise DescriptionError(
            file, 0, part, f"exactly one match expected, found {', '.join(candidates)}"
        )
    return candidates[0] if candidates else None


@dataclass(slots=True, frozen=True)
class ResolvedPart:
    """A part name resolved against a db: the expanded `name`, the `ref_name` of the db part
    file that holds it and its element `index` in that file's group."""

    name: str
    ref_name: str
    index: int


def resolve_part(part: str, db_dir: Path) -> ResolvedPart:
    """ResolvedPart for @p part, by match_refname over the expanded names of the db's part
    files, see expand_refname. DescriptionError with difflib close matches when none match,
    listing every candidate when several do or when several files expand to the matched name."""
    mcu_dir = db_dir / "mcu"
    expanded: dict[str, list[tuple[str, int]]] = {}
    for stem in sorted(p.stem for p in mcu_dir.glob("*.xml")):
        try:
            names = expand_refname(stem)
        except DescriptionError:
            continue
        for name, index in names:
            expanded.setdefault(name, []).append((stem, index))
    found = match_refname(part, list(expanded), file=str(db_dir))
    if found is not None:
        sources = expanded[found]
        if len(sources) > 1:
            files = ", ".join(ref_name for ref_name, _ in sources)
            raise DescriptionError(str(db_dir), 0, part, f"exactly one file, found {files}")
        ref_name, index = sources[0]
        return ResolvedPart(name=found, ref_name=ref_name, index=index)
    close = difflib.get_close_matches(part, list(expanded), n=5)
    if close:
        raise DescriptionError(
            str(db_dir), 0, part, f"a known part, close matches: {', '.join(close)}"
        )
    raise DescriptionError(str(db_dir), 0, part, "a known part")


def _wildcard_prefix_matches(pattern: str, text: str) -> bool:
    if len(text) < len(pattern):
        return False
    return all(p == "x" or p == text[i] for i, p in enumerate(pattern))


def resolve_svd_stem(
    refname: str, svd_dirs: Sequence[Path], *, core: str | None, file: str
) -> tuple[str, Path]:
    stem_dirs: dict[str, Path] = {}
    for svd_dir in svd_dirs:
        for svd_file in sorted(svd_dir.glob("*.svd")):
            stem_dirs.setdefault(svd_file.stem, svd_dir)
    groups: dict[str, list[str]] = {}
    for stem in stem_dirs:
        base = _CORE_SUFFIX_RE.sub("", stem)
        groups.setdefault(base, []).append(stem)
    matches = sorted(
        (base for base in groups if _wildcard_prefix_matches(base, refname)),
        key=len,
        reverse=True,
    )
    if not matches:
        raise DescriptionError(file, 0, refname, "an SVD file stem matching this part")
    variants = sorted(groups[matches[0]])
    if len(variants) == 1:
        stem = variants[0]
        return stem, stem_dirs[stem]
    if core is not None:
        for stem in variants:
            if core in stem:
                return stem, stem_dirs[stem]
        raise DescriptionError(file, 0, refname, f"a core matching one of {', '.join(variants)}")
    raise DescriptionError(file, 0, refname, f"core=, candidates {', '.join(variants)}")


def _patch_files() -> list[Path]:
    if not _PATCHES_DIR.is_dir():
        return []
    return sorted(_PATCHES_DIR.glob("*.toml"))


def _core_files() -> list[Path]:
    if not _CORE_DIR.is_dir():
        return []
    return sorted(_CORE_DIR.glob("*.toml"))


def _core_sources(
    svd_path: Path, svd_dirs: Sequence[Path]
) -> tuple[Path | None, Path | None, list[Path]]:
    if not ENABLED:
        return None, None, []
    cpu = part_cpu(svd_path)
    if cpu is None or cpu not in ENABLED:
        return None, None, []
    core_svd = find_core_svd(cpu, _svd_dirs(svd_dirs))
    trace = _CORE_DIR / f"Cortex-M-trace-{cpu}.svd"
    if not trace.is_file():
        raise MissingSource(
            "<package>", "core_trace", f"the authored trace SVD of {cpu} at {trace}", path=trace
        )
    patches = load_patches(_core_files(), part=cpu, svd_name=core_svd.name)
    return core_svd, trace, [loaded.path for loaded in patches]


def read_db_part(mcu_db: Path, name: str) -> DbPart:
    """read_part of the part file @p mcu_db for the expanded name @p name, corrected by the
    `[[part_facts]]` rows of the package patches, see corrected_part."""
    part = read_part(mcu_db.read_bytes(), file=str(mcu_db), name=name)
    return corrected_part(part, _patch_files())


def _svd_exception(
    refname: str, db_part: DbPart, *, search: SearchPaths
) -> tuple[str, Path] | None:
    for loaded in load_patches(_patch_files(), part=refname, svd_name="", db_part=db_part):
        if loaded.patch.svd is not None:
            name = loaded.patch.svd.name
            for svd_dir in search.svd_dirs:
                if (svd_dir / f"{name}.svd").is_file():
                    return name, svd_dir
            return name, search.svd_dirs[0] if search.svd_dirs else Path()
    return None


def _cmsis_stem(refname: str, suffix: str | None) -> str:
    return f"{line_name(refname).removesuffix('xx').lower()}{suffix or 'xx'}.h"


def _cmsis_candidates(refname: str, search: SearchPaths, stem: str) -> list[Path]:
    if search.cmsis_device_dirs is not None:
        return [device_dir / stem for device_dir in search.cmsis_device_dirs]
    if len(refname) < 7:
        return []
    family = refname[5:7]
    repo = Path("~/STM32Cube/Repository").expanduser()
    return [
        fw_dir / "Drivers" / "CMSIS" / "Device" / "ST" / f"STM32{family}xx" / "Include" / stem
        for fw_dir in sorted(repo.glob(f"STM32Cube_FW_{family}_V*"), key=_version_key, reverse=True)
    ]


def _cmsis_header_path(refname: str, search: SearchPaths, suffix: str | None = None) -> Path | None:
    stem = _cmsis_stem(refname, suffix)
    for candidate in _cmsis_candidates(refname, search, stem):
        if candidate.is_file():
            return candidate
    return None


def _missing_cmsis_header(refname: str, search: SearchPaths, suffix: str | None) -> MissingSource:
    stem = _cmsis_stem(refname, suffix)
    tried = [candidate.parent for candidate in _cmsis_candidates(refname, search, stem)]
    repository = Path("~/STM32Cube/Repository").expanduser()
    where = ", ".join(str(directory) for directory in tried)
    if not tried:
        where = (
            f"no directory, {repository} holds no STM32Cube_FW_<family>_V*,"
            " set POPCORN_CMSIS_DEVICE_DIRS"
        )
    return MissingSource(
        refname,
        "cmsis_header",
        f"the CMSIS device header {stem} for the IRQ names, searched {where}",
        path=tried[0] if tried else repository,
    )


def _require(
    path: Path, file: str, key: str, expected: str, *, missing: Path | None = None
) -> None:
    if absent(path):
        raise MissingSource(file, key, expected, path=path if missing is None else missing)
    if not path.is_file():
        raise DescriptionError(file, 0, key, expected)


def _svd_dirs(svd_dirs: Sequence[Path]) -> list[Path]:
    present = [svd_dir for svd_dir in svd_dirs if not absent(svd_dir)]
    if present:
        return present
    if svd_dirs:
        missing = svd_dirs[0]
        source = "POPCORN_STM32_SVD_DIRS or the search paths"
    else:
        st_root = Path("~/st").expanduser()
        missing = st_root if absent(st_root) else st_root / "stm32cubeclt_*"
        source = f"an ST install under {st_root} or POPCORN_STM32_SVD_DIRS"
    raise MissingSource(
        "<search>",
        "svd_dirs",
        f"at least one existing SVD directory to search, from {source}",
        path=missing,
    )


def _svd_path(
    refname: str,
    db_part: DbPart,
    *,
    core: str | None,
    svd: Path | None,
    search: SearchPaths,
    file: str,
) -> Path:
    if svd is not None:
        return svd
    exception = _svd_exception(refname, db_part, search=search)
    if exception is not None:
        name, svd_dir = exception
        svd_path = svd_dir / f"{name}.svd"
        _require(svd_path, str(svd_dir), refname, f"an SVD file at {svd_path}")
        return svd_path
    stem, svd_dir = resolve_svd_stem(refname, _svd_dirs(search.svd_dirs), core=core, file=file)
    return svd_dir / f"{stem}.svd"


_DIE_IP_MEMO_SIZE = 64
die_ip_memo: OrderedDict[tuple[object, ...], dict[str, Path]] = OrderedDict()


def _stat_key(path: Path) -> tuple[str, int, int] | None:
    try:
        info = path.stat()
    except OSError:
        return None
    return (path.name, info.st_size, info.st_mtime_ns)


def die_ip_sources(
    db_part: DbPart,
    mcu_db: Path,
    svd_path: Path,
    *,
    core: str | None,
    search: SearchPaths,
) -> dict[str, Path]:
    """Instance -> donor part file for the instances @p db_part's package drops. The donor is
    the reference by reference_rank among the part files next to @p mcu_db of the same die
    whose SVD, resolved as find_sources resolves it, has @p svd_path's file name. Candidates are
    the part files whose name starts with that SVD's stem, wildcards matched, and SVDs are
    resolved in rank order up to the first match. A part that resolves its SVD through an `[svd]`
    patch exception or an explicit SVD of another name has no candidate. A part file that cannot
    be read, that read_part refuses, or whose SVD does not resolve is no candidate. Maps every
    instance die_ips gives, empty when @p db_part is the reference. Results are memoized in the
    process, 64 entries, keyed on the inputs, the selected name, the die of @p db_part, the bytes
    of every package patch file, which hold the `[[part_facts]]` rows and the `[svd]` exceptions
    the scan reads, and the name, size and mtime of every candidate file, so an edit of a
    candidate file or of a patch file gives a new scan."""
    base = _CORE_SUFFIX_RE.sub("", svd_path.stem)
    candidates = [
        path
        for path in sorted(mcu_db.parent.glob("*.xml"))
        if path != mcu_db and _wildcard_prefix_matches(base, path.stem)
    ]
    files = _patch_files()
    facts: dict[str, PartFact] | None
    patches_key: tuple[tuple[Path, bytes], ...] | None
    try:
        patches_key = patch_contents(files)
        facts = part_facts(files)
    except OSError, DescriptionError:
        facts = None
        patches_key = None
    key = (
        mcu_db,
        _stat_key(mcu_db),
        db_part.ref_name,
        db_part.die,
        patches_key,
        svd_path.name,
        core,
        tuple(search.svd_dirs),
        tuple(_stat_key(path) for path in candidates),
    )
    memoized = die_ip_memo.pop(key, None)
    if memoized is not None:
        die_ip_memo[key] = memoized
        return dict(memoized)
    found = _scan_die_ips(db_part, svd_path, candidates, facts, core=core, search=search)
    die_ip_memo[key] = found
    if len(die_ip_memo) > _DIE_IP_MEMO_SIZE:
        die_ip_memo.popitem(last=False)
    return dict(found)


def _scan_die_ips(
    db_part: DbPart,
    svd_path: Path,
    candidates: Sequence[Path],
    facts: Mapping[str, PartFact] | None,
    *,
    core: str | None,
    search: SearchPaths,
) -> dict[str, Path]:
    if facts is None:
        return {}
    own_rank = reference_rank(db_part)
    ranked: list[tuple[tuple[int, int, str], Path, DbPart]] = []
    for path in candidates:
        try:
            group = read_part(path.read_bytes(), file=str(path))
            members = [
                with_part_facts(group.select(name, file=str(path)), facts)
                for name, _ in expand_refname(group.ref_name)
            ]
        except OSError, DescriptionError:
            continue
        for candidate in members:
            rank = reference_rank(candidate)
            if candidate.die == db_part.die and rank < own_rank:
                ranked.append((rank, path, candidate))
    for _, donor_path, donor in sorted(ranked, key=lambda entry: entry[0]):
        try:
            resolved = _svd_path(
                donor.ref_name, donor, core=core, svd=None, search=search, file=str(donor_path)
            )
        except DescriptionError:
            continue
        if resolved.name == svd_path.name:
            return {ip.instance: donor_path for ip in die_ips(db_part, donor)}
    return {}


pad_reference_memo: OrderedDict[tuple[object, ...], Path] = OrderedDict()


def pad_reference(db_part: DbPart, mcu_db: Path) -> Path:
    """Part file of the reference by reference_rank among the parts of @p db_part's die, @p mcu_db
    included: the part files next to @p mcu_db whose name starts with the family prefix of
    @p db_part, `STM32L4` for `STM32L476RCTx`, read with the `[[part_facts]]` dies. The pads of a
    die's ADC channels are those of its reference, so a package that bonds fewer pins keeps every
    pad, and parts of one die that resolve different SVDs share one reference. A part file that
    cannot be read or that read_part refuses is no candidate. Results are memoized in the
    process, 64 entries, keyed on the inputs, the die of @p db_part, the bytes of every package
    patch file and the name, size and mtime of every candidate file."""
    candidates = sorted(mcu_db.parent.glob(f"{db_part.ref_name[:7]}*.xml"))
    if mcu_db not in candidates:
        candidates.append(mcu_db)
    files = _patch_files()
    try:
        patches_key: tuple[tuple[Path, bytes], ...] | None = patch_contents(files)
        facts = part_facts(files)
    except OSError, DescriptionError:
        patches_key = None
        facts = {}
    key = (mcu_db, db_part.die, patches_key, tuple(_stat_key(path) for path in candidates))
    memoized = pad_reference_memo.pop(key, None)
    if memoized is None:
        memoized = _scan_pad_reference(db_part, mcu_db, candidates, facts)
    pad_reference_memo[key] = memoized
    if len(pad_reference_memo) > _DIE_IP_MEMO_SIZE:
        pad_reference_memo.popitem(last=False)
    return memoized


def _scan_pad_reference(
    db_part: DbPart, mcu_db: Path, candidates: Sequence[Path], facts: Mapping[str, PartFact]
) -> Path:
    best = (reference_rank(db_part), mcu_db)
    for path in candidates:
        try:
            group = read_part(path.read_bytes(), file=str(path))
            members = [
                with_part_facts(group.select(name, file=str(path)), facts)
                for name, _ in expand_refname(group.ref_name)
            ]
        except OSError, DescriptionError:
            continue
        for candidate in members:
            rank = reference_rank(candidate)
            if candidate.die == db_part.die and rank < best[0]:
                best = (rank, path)
    return best[1]


def find_sources(
    part: str,
    *,
    core: str | None = None,
    svd: Path | None = None,
    cubemx_db: Path | None = None,
    cmsis_header: Path | None = None,
    search: SearchPaths | None = None,
    require_cmsis_header: bool = False,
) -> Sources:
    """Sources of @p part: db files by exact db lookup, the rzone file of the db or, when the db
    has none for the part, the packaged rzone facts file (`Sources.rzone_facts`), SVD by
    family-prefix matching across @p search's directories (or the spec 04 defaults, when
    @p search is None), CMSIS header optionally, named `<line><suffix>.h` by the `[cmsis]
    suffix` of the part's patches and `<line>xx.h` without one, every patch file in the package
    whose [match] selects this part and the resolved SVD file name, the GPIO modes file of the
    part's GPIO IP version when it exists, None otherwise, and the die_ip_sources donors.
    MissingSource, a MissingInput and a DescriptionError, naming the path when a required source
    does not exist: no CMSIS header with @p require_cmsis_header, naming the header and the
    directories searched, no CubeMX db, no existing SVD directory, an absent db or SVD file, an
    absent rzone file with no packaged facts file, whose path it names. DescriptionError for an
    unknown part in an existing db, or a source that exists but is not a file."""
    search = search or default_search_paths()
    db_dir = cubemx_db or search.cubemx_db
    if absent(db_dir / "mcu"):
        raise MissingSource(
            str(db_dir),
            "cubemx_db",
            f"a CubeMX db with an mcu directory at {db_dir}, set POPCORN_CUBEMX_DB",
            path=db_dir,
        )
    resolved = resolve_part(part, db_dir)
    refname = resolved.name

    mcu_db = db_dir / "mcu" / f"{resolved.ref_name}.xml"
    _require(mcu_db, str(db_dir), refname, f"a db file at {mcu_db}")
    db_part = read_db_part(mcu_db, refname)

    rzone_file = db_dir / "mcu" / "memory" / rzone_file_name(db_part)
    rzone: Path | None = rzone_file
    facts: Path | None = None
    if absent(rzone_file):
        facts = facts_path(db_part)
        expected = f"an rzone file at {rzone_file} or a packaged rzone facts file at {facts}"
        _require(facts, str(db_dir), refname, expected, missing=rzone_file)
        rzone = None
    else:
        _require(rzone_file, str(db_dir), refname, f"an rzone file at {rzone_file}")
    modes_name = gpio_modes_file_name(db_part)
    gpio_modes = db_dir / "mcu" / "IP" / modes_name if modes_name is not None else None
    if gpio_modes is not None and not gpio_modes.is_file():
        gpio_modes = None

    svd_path = _svd_path(refname, db_part, core=core, svd=svd, search=search, file=str(db_dir))
    patches = load_patches(_patch_files(), part=refname, svd_name=svd_path.name, db_part=db_part)
    suffix = cmsis_suffix(patches)
    cmsis_header_path = (
        cmsis_header if cmsis_header is not None else _cmsis_header_path(refname, search, suffix)
    )
    if cmsis_header_path is None and require_cmsis_header:
        raise _missing_cmsis_header(refname, search, suffix)
    core_svd, core_trace, core_patches = _core_sources(svd_path, search.svd_dirs)

    return Sources(
        part=refname,
        svd=svd_path,
        mcu_db=mcu_db,
        rzone=rzone,
        cmsis_header=cmsis_header_path,
        patches=[loaded.path for loaded in patches],
        gpio_modes=gpio_modes,
        rzone_facts=facts,
        die_ip=die_ip_sources(db_part, mcu_db, svd_path, core=core, search=search),
        pad_reference=pad_reference(db_part, mcu_db),
        core_svd=core_svd,
        core_trace=core_trace,
        core_patches=core_patches,
    )


def pin_data_sources(
    part: str,
    *,
    pin_data: Path,
    core: str | None = None,
    svd: Path | None = None,
    cmsis_header: Path | None = None,
    search: SearchPaths | None = None,
) -> Sources:
    """Sources of @p part for a shipped description: the part and GPIO modes files of a
    STM32_open_pin_data checkout at @p pin_data, laid out as a CubeMX db's `mcu/` and `mcu/IP/`,
    the packaged rzone facts file in place of the rzone, and the SVD, CMSIS header, patches and
    die_ip_sources donors, these from the checkout's part files, as find_sources finds them.
    Reads no file of the CubeMX db. MissingSource naming the path when the checkout, the part or
    modes file, or the SVD does not exist. DescriptionError for
    an unknown part, a part without a GPIO IP version, or no packaged facts file for its rzone."""
    search = search or default_search_paths()
    if absent(pin_data / "mcu"):
        raise MissingSource(
            str(pin_data),
            "pin_data",
            f"a STM32_open_pin_data checkout with an mcu directory at {pin_data}",
            path=pin_data,
        )
    resolved = resolve_part(part, pin_data)
    refname = resolved.name
    mcu_db = pin_data / "mcu" / f"{resolved.ref_name}.xml"
    _require(mcu_db, str(pin_data), refname, f"a part file at {mcu_db}")
    db_part = read_db_part(mcu_db, refname)
    modes_name = gpio_modes_file_name(db_part)
    if modes_name is None:
        raise DescriptionError(str(mcu_db), 0, "GPIO", "a GPIO IP with a version")
    gpio_modes = pin_data / "mcu" / "IP" / modes_name
    _require(gpio_modes, str(pin_data), refname, f"a GPIO modes file at {gpio_modes}")
    facts = facts_path(db_part)
    if not facts.is_file():
        raise DescriptionError(str(mcu_db), 0, refname, f"a packaged rzone facts file at {facts}")
    svd_path = _svd_path(refname, db_part, core=core, svd=svd, search=search, file=str(pin_data))
    patches = load_patches(_patch_files(), part=refname, svd_name=svd_path.name, db_part=db_part)
    suffix = cmsis_suffix(patches)
    cmsis_header_path = (
        cmsis_header if cmsis_header is not None else _cmsis_header_path(refname, search, suffix)
    )
    core_svd, core_trace, core_patches = _core_sources(svd_path, search.svd_dirs)
    return Sources(
        part=refname,
        svd=svd_path,
        mcu_db=mcu_db,
        rzone=None,
        cmsis_header=cmsis_header_path,
        patches=[loaded.path for loaded in patches],
        gpio_modes=gpio_modes,
        rzone_facts=facts,
        die_ip=die_ip_sources(db_part, mcu_db, svd_path, core=core, search=search),
        pad_reference=pad_reference(db_part, mcu_db),
        core_svd=core_svd,
        core_trace=core_trace,
        core_patches=core_patches,
    )


def _sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def compute_source_digests(sources: Sources) -> dict[str, str]:
    """SHA-256 hex digest of each of @p sources's files, keyed svd and mcu_db, rzone when set
    or else rzone_facts when set, cmsis_header and gpio_modes when present, patch:<file name>
    per patch file, die_ip:<instance> per die_ip entry, pad_reference when set, core_svd and
    core_trace when set and core_patch:<file name> per core patch file."""
    digests = {
        "svd": _sha256_bytes(sources.svd.read_bytes()),
        "mcu_db": _sha256_bytes(sources.mcu_db.read_bytes()),
    }
    if sources.rzone is not None:
        digests["rzone"] = _sha256_bytes(sources.rzone.read_bytes())
    elif sources.rzone_facts is not None:
        digests["rzone_facts"] = _sha256_bytes(sources.rzone_facts.read_bytes())
    if sources.cmsis_header is not None:
        digests["cmsis_header"] = _sha256_bytes(sources.cmsis_header.read_bytes())
    if sources.gpio_modes is not None:
        digests["gpio_modes"] = _sha256_bytes(sources.gpio_modes.read_bytes())
    for patch_path in sources.patches:
        digests[f"patch:{patch_path.name}"] = _sha256_bytes(patch_path.read_bytes())
    for instance, donor_path in sources.die_ip.items():
        digests[f"die_ip:{instance}"] = _sha256_bytes(donor_path.read_bytes())
    if sources.pad_reference is not None:
        digests["pad_reference"] = _sha256_bytes(sources.pad_reference.read_bytes())
    if sources.core_svd is not None:
        digests["core_svd"] = _sha256_bytes(sources.core_svd.read_bytes())
    if sources.core_trace is not None:
        digests["core_trace"] = _sha256_bytes(sources.core_trace.read_bytes())
    for core_patch in sources.core_patches:
        digests[f"core_patch:{core_patch.name}"] = _sha256_bytes(core_patch.read_bytes())
    return digests


def facts_path(part: DbPart) -> Path:
    """Path of the packaged rzone facts file standing for the CubeMX rzone of @p part,
    `rzone/<rzone file stem>.toml`, whether or not it exists."""
    return _RZONE_FACTS_DIR / f"{Path(rzone_file_name(part)).stem}.toml"


def builder_digest() -> str:
    """SHA-256 over this package's own .py files, patches/*.toml, rzone/*.toml, core/*.toml and
    core/*.svd bytes, sorted path order, so a builder edit invalidates the cache without a version
    bump."""
    package_dir = Path(__file__).parent
    paths = sorted(
        {
            *package_dir.rglob("*.py"),
            *_PATCHES_DIR.glob("*.toml"),
            *_RZONE_FACTS_DIR.glob("*.toml"),
            *_CORE_DIR.glob("*.toml"),
            *_CORE_DIR.glob("*.svd"),
        }
    )
    hasher = hashlib.sha256()
    for path in paths:
        label = (
            path.relative_to(package_dir)
            if path.is_relative_to(package_dir)
            else Path(path.parent.name, path.name)
        )
        hasher.update(str(label).encode())
        hasher.update(path.read_bytes())
    return hasher.hexdigest()


def generator_string() -> str:
    """'popcorn.stm32.description <popcorn version> <builder digest[:12]>'."""
    version = importlib.metadata.version("popcorn")
    return f"popcorn.stm32.description {version} {builder_digest()[:12]}"
