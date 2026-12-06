"""The core pass: the Arm core's memory-mapped blocks as peripherals.

The ST core SVD of the part's core, `Core/<name>.svd` of the ST SVD directories, and the authored
trace SVD of this package give the blocks. The pass wraps each SVD peripheral, defaults every
register of the ST SVD to an unknown reset, applies the core patch files with the engine of the
part patches, strips the peripheral prefix of the ST register names and checks the result on
absolute register byte spans. The pass reads no vendor patch: `[match] parts` of a core patch names
the core, such as `CM33`.
"""

import re
import xml.etree.ElementTree as ET
from collections.abc import Sequence
from dataclasses import dataclass
from pathlib import Path

from popcorn.stm32.description._errors import DescriptionError, MissingSource
from popcorn.stm32.description._model import CoreDesc, PeripheralDesc
from popcorn.stm32.description._patches import PatchTarget, apply_patches, load_patches
from popcorn.stm32.description._register_names import ancestors, bare_register_names
from popcorn.stm32.description._svd import SvdDevice, expand_svd

CORE_SVD = {"CM33": "Cortex-M33", "CM4": "Cortex-M4", "CM3": "Cortex-M3"}
"""ST core SVD file stem of each core the pass knows, by the SVD `cpu/name` of the part."""

ENABLED: frozenset[str] = frozenset({"CM33", "CM4", "CM3"})
"""Cores whose parts get `core_peripherals`. A core outside it gets an empty list."""

_CPU_RE = re.compile(rb"<cpu>\s*<name>\s*([^<]*?)\s*</name>")
_UNSUPPORTED_TABLES = ("core", "irqs", "alternates", "memory", "signature", "cmsis")


@dataclass(slots=True, frozen=True, kw_only=True)
class CoreSources:
    """Files of one core pass. `svd` is the ST core SVD, `trace` the authored SVD of the trace
    blocks or None, `patches` the core patch files in application order."""

    svd: Path
    trace: Path | None = None
    patches: Sequence[Path] = ()


def part_cpu(svd: Path) -> str | None:
    """The `cpu/name` of the part SVD @p svd, `CM33` for the U5 and H5 parts, None when the
    file names none."""
    found = _CPU_RE.search(svd.read_bytes())
    return None if found is None else found.group(1).decode("utf-8")


def find_core_svd(cpu: str, svd_dirs: Sequence[Path]) -> Path:
    """The ST core SVD of @p cpu, `Core/<name>.svd` under the first of @p svd_dirs that holds
    it, in the order of @p svd_dirs. MissingSource naming the path under the first directory
    when none holds it."""
    name = f"{CORE_SVD[cpu]}.svd"
    for svd_dir in svd_dirs:
        candidate = svd_dir / "Core" / name
        if candidate.is_file():
            return candidate
    searched = svd_dirs[0] / "Core" / name if svd_dirs else Path("Core") / name
    raise MissingSource(
        "<search>",
        "core_svd",
        f"the core SVD {name} under Core/ of one of {len(svd_dirs)} SVD directories",
        path=searched,
    )


def _inherited_masks(element: ET.Element, inherited: bool, path: str) -> list[str]:
    found: list[str] = []
    has_mask = inherited or element.find("resetMask") is not None
    name = element.findtext("name") or ""
    here = (
        f"{path}.{name}" if name and element.tag in ("peripheral", "cluster", "register") else path
    )
    if element.tag == "register" and not has_mask:
        found.append(here)
    for child in element:
        if child.tag in ("peripherals", "peripheral", "registers", "cluster", "register"):
            found.extend(_inherited_masks(child, has_mask, here))
    return found


def registers_without_mask(svd: Path) -> list[str]:
    """`<peripheral>.<register>` of each register of the authored SVD @p svd that has no
    `resetMask` of its own, of its cluster, of its peripheral or of the device."""
    root = ET.fromstring(svd.read_bytes())
    return [name.removeprefix(".") for name in _inherited_masks(root, False, "")]


def _check_fields(peripheral: PeripheralDesc, *, file: str) -> None:
    for register in peripheral.registers:
        taken = 0
        for field in register.fields:
            key = f"{peripheral.name}.{register.name}.{field.name}"
            if field.lsb + field.width > register.width:
                raise DescriptionError(
                    file, 0, key, f"bits inside the {register.width}-bit register"
                )
            bits = ((1 << field.width) - 1) << field.lsb
            if taken & bits:
                raise DescriptionError(file, 0, key, "bits clear of the other fields")
            taken |= bits


def _linked(first: tuple[str, str | None], second: tuple[str, str | None]) -> bool:
    return (
        first[1] == second[0]
        or second[1] == first[0]
        or (first[1] is not None and first[1] == second[1])
    )


def validate_core_peripherals(peripherals: Sequence[PeripheralDesc], *, file: str) -> None:
    """DescriptionError naming @p file when two peripherals share a name, a register ends past
    its peripheral's `size`, a register has fields covering a bit twice or past its width, two
    registers of one peripheral overlap with no `alternate_of` link between them, or a register
    of one peripheral overlaps a register of another. Spans are absolute register bytes, base
    plus offset, so peripheral windows may nest, as an `_NS` bank at +0x20000 makes them."""
    names: set[str] = set()
    spans: list[tuple[int, int, str, str]] = []
    for peripheral in peripherals:
        if peripheral.name in names:
            raise DescriptionError(file, 0, peripheral.name, "each peripheral name once")
        names.add(peripheral.name)
        _check_fields(peripheral, file=file)
        own: list[tuple[int, int, str, str | None]] = []
        for register in peripheral.registers:
            width = max(register.width // 8, 1)
            key = f"{peripheral.name}.{register.name}"
            if register.offset + width > peripheral.size:
                raise DescriptionError(
                    file, 0, key, f"a register inside the size {peripheral.size:#x}"
                )
            start = peripheral.base + register.offset
            own.append((start, start + width, register.name, register.alternate_of))
            spans.append((start, start + width, peripheral.name, register.name))
        own.sort()
        for index, (_, end, name, link) in enumerate(own):
            for other_start, _, other, other_link in own[index + 1 :]:
                if other_start >= end:
                    break
                if not _linked((name, link), (other, other_link)):
                    raise DescriptionError(
                        file, 0, f"{peripheral.name}.{other}", f"a span clear of {name}"
                    )
    spans.sort()
    top_end = 0
    top: tuple[str, str] = ("", "")
    for start, end, peripheral, register in spans:
        if start < top_end and top[0] != peripheral:
            raise DescriptionError(
                file, 0, f"{peripheral}.{register}", f"a span clear of {top[0]}.{top[1]}"
            )
        if end > top_end:
            top_end, top = end, (peripheral, register)


def _wrap(device: SvdDevice, *, unknown_reset: bool) -> list[PeripheralDesc]:
    wrapped: list[PeripheralDesc] = []
    for source in device.peripherals:
        if unknown_reset:
            for register in source.registers:
                register.reset = 0
                register.reset_mask = 0
        wrapped.append(
            PeripheralDesc(
                name=source.name,
                ip=source.name,
                ip_version="",
                base=source.base,
                size=source.size,
                registers=source.registers,
                cross_rules=[],
                irqs=[],
            )
        )
    return wrapped


def build_core_peripherals(cpu: str, sources: CoreSources) -> list[PeripheralDesc]:
    """The core peripherals of @p cpu from @p sources, sorted by base then name. The ST SVD
    registers no patch resets get reset 0 and reset mask 0, the authored trace SVD keeps the
    resets it states and must state a `resetMask` for every register. A @p cpu with no entry in
    CORE_SVD gives []. DescriptionError for an authored register with no `resetMask`, a core patch
    that holds a table about anything but peripherals or a `[[registers]]` rule with no
    `reset_mask`, or a result that validate_core_peripherals refuses."""
    if cpu not in CORE_SVD:
        return []
    file = str(sources.svd)
    st = expand_svd(sources.svd.read_bytes(), file=file)
    peripherals = _wrap(st, unknown_reset=True)
    authored: set[str] = set()
    derived_from = {p.name: p.derived_from for p in st.peripherals}
    if sources.trace is not None:
        missing = registers_without_mask(sources.trace)
        if missing:
            raise DescriptionError(str(sources.trace), 0, missing[0], "a resetMask")
        trace = expand_svd(sources.trace.read_bytes(), file=str(sources.trace))
        extra = _wrap(trace, unknown_reset=False)
        authored = {p.name for p in extra}
        peripherals.extend(extra)
    loaded = load_patches(list(sources.patches), part=cpu, svd_name=sources.svd.name)
    for patch in loaded:
        for table in _UNSUPPORTED_TABLES:
            if getattr(patch.patch, table) is not None:
                raise DescriptionError(str(patch.path), 0, table, "no table in a core patch")
        for index, rule in enumerate(patch.patch.registers or []):
            if rule.reset_mask is None:
                raise DescriptionError(
                    str(patch.path), 0, f"registers[{index}].reset_mask", "a reset_mask"
                )
    target = PatchTarget(
        peripherals=peripherals,
        irqs=[],
        core=CoreDesc(
            cpu=cpu,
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
        ),
    )
    apply_patches(loaded, target)
    for peripheral in target.peripherals:
        if peripheral.name not in authored:
            bare_register_names(peripheral, ancestors(peripheral.name, derived_from))
    for peripheral in target.peripherals:
        peripheral.ip = peripheral.name
    result = sorted(target.peripherals, key=lambda p: (p.base, p.name))
    validate_core_peripherals(result, file=file)
    return result
