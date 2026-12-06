"""Canonical text dumps of an PartDescription and the golden digest file they round-trip through.

Table format, one line per item, in description order (already deterministic, spec 04):
  P name base size ip bonded bonded_channels [bonded_b bonded_channels_b] [pads channel_pins]
  R periph reg offset width access reset mask nfields alternate_of aliases
  F periph reg field lsb width access on_write on_read
  I number name
  Q periph number name
  CP, CR, CF  the core_peripherals, one table of its own: the P, R and F formats with the prefix
    C in front of the letter
  A periph pin af signal
  G name start size kind read write execute secure physical content
  C cpu revision fpu fpu_double mpu mpu_regions mpu_regions_secure sau_regions trustzone dsp
    nvic_prio_bits num_irqs vendor_systick_config reset_clock_hz
Addresses, offsets, resets and masks are lower-case hex; every other number is decimal; a missing
optional value is "-", a bracketed group is written only when its value is present. Register
aliases are joined by commas. ADC pads are the channel, `n` for a negative or `b` for a bank B
pad, `:` and the pin, such as `3n:PA7`, joined by commas. Region content is offset:hexbytes
pieces joined by commas.
"""

import hashlib
import json
from collections.abc import Sequence
from dataclasses import dataclass
from pathlib import Path
from typing import TypedDict, cast

from popcorn.stm32.description._model import AdcPadDesc, PadRole, PartDescription, PeripheralDesc
from popcorn.stm32.description._patches import PatchReport

_TABLES = (
    "peripherals",
    "registers",
    "fields",
    "regions",
    "irqs",
    "peripheral_irqs",
    "core",
    "core_peripherals",
    "alternates",
)


class GoldenCountsDict(TypedDict):
    peripherals: int
    registers: int
    fields: int
    regions: int
    irqs: int
    aliases: int
    cross_rules: int
    patched_fields: int
    alternates: int
    core_registers: int


class GoldenTablesDict(TypedDict):
    peripherals: str
    registers: str
    fields: str
    regions: str
    irqs: str
    peripheral_irqs: str
    core: str
    core_peripherals: str
    alternates: str


class GoldenFile(TypedDict):
    part: str
    svd_sha256: str
    counts: GoldenCountsDict
    tables: GoldenTablesDict


_PAD_SUFFIX = {PadRole.POSITIVE: "", PadRole.NEGATIVE: "n", PadRole.BANK_B: "b"}


def _pads(pads: list[AdcPadDesc] | None) -> str:
    if pads is None:
        return ""
    return " pads " + ",".join(
        f"{pad.channel}{_PAD_SUFFIX[pad.role]}:P{pad.port}{pad.pin}" for pad in pads
    )


def _peripheral_lines(peripherals: Sequence[PeripheralDesc], prefix: str) -> list[str]:
    return [
        f"{prefix}P {p.name} {p.base:#010x} {p.size:#010x} {p.ip} "
        f"{f'{p.bonded:#06x}' if p.bonded is not None else '-'} "
        f"{f'{p.bonded_channels:#010x}' if p.bonded_channels is not None else '-'}"
        f"{f' bonded_b {p.bonded_channels_b:#010x}' if p.bonded_channels_b is not None else ''}"
        f"{_pads(p.channel_pins)}"
        for p in peripherals
    ]


def _register_lines(peripherals: Sequence[PeripheralDesc], prefix: str) -> list[str]:
    lines: list[str] = []
    for p in peripherals:
        for r in p.registers:
            alt = r.alternate_of if r.alternate_of is not None else "-"
            aliases = ",".join(r.aliases) if r.aliases else "-"
            lines.append(
                f"{prefix}R {p.name} {r.name} {r.offset:#06x} {r.width} {r.acc.value} "
                f"{r.reset:#010x} {r.reset_mask:#010x} {len(r.fields)} {alt} {aliases}"
            )
    return lines


def _field_lines(peripherals: Sequence[PeripheralDesc], prefix: str) -> list[str]:
    lines: list[str] = []
    for p in peripherals:
        for r in p.registers:
            for f in r.fields:
                lines.append(
                    f"{prefix}F {p.name} {r.name} {f.name} {f.lsb} {f.width} {f.acc.value} "
                    f"{f.on_write.value} {f.on_read.value}"
                )
    return lines


def _dump_peripherals(description: PartDescription) -> str:
    return "\n".join(_peripheral_lines(description.peripherals, "")) + "\n"


def _dump_registers(description: PartDescription) -> str:
    return "\n".join(_register_lines(description.peripherals, "")) + "\n"


def _dump_fields(description: PartDescription) -> str:
    return "\n".join(_field_lines(description.peripherals, "")) + "\n"


def _dump_core_peripherals(description: PartDescription) -> str:
    core = description.core_peripherals
    lines = [
        *_peripheral_lines(core, "C"),
        *_register_lines(core, "C"),
        *_field_lines(core, "C"),
    ]
    return "\n".join(lines) + "\n"


def _dump_irqs(description: PartDescription) -> str:
    lines = [f"I {irq.number} {irq.name}" for irq in description.irqs]
    return "\n".join(lines) + "\n"


def _dump_peripheral_irqs(description: PartDescription) -> str:
    lines = [
        f"Q {p.name} {irq.number} {irq.name}" for p in description.peripherals for irq in p.irqs
    ]
    return "\n".join(lines) + "\n"


def _dump_alternates(description: PartDescription) -> str:
    lines = [
        f"A {p.name} {a.pin} {a.af} {a.signal}"
        for p in description.peripherals
        for a in p.alternates or []
    ]
    return "\n".join(lines) + "\n"


def _dump_regions(description: PartDescription) -> str:
    lines: list[str] = []
    for r in description.regions:
        physical = f"{r.physical:#010x}" if r.physical is not None else "-"
        content = (
            ",".join(f"{piece.offset:#x}:{bytes(piece.data).hex()}" for piece in r.content)
            if r.content
            else "-"
        )
        lines.append(
            f"G {r.name} {r.start:#010x} {r.size:#010x} {r.kind.value} "
            f"{int(r.acc.read)} {int(r.acc.write)} {int(r.acc.execute)} {int(r.secure)} {physical} "
            f"{content}{f' fill {r.fill:#04x}' if r.fill is not None else ''}"
        )
    return "\n".join(lines) + "\n"


def _dump_core(description: PartDescription) -> str:
    core = description.core
    return (
        f"C {core.cpu} {core.revision} {int(core.fpu)} {int(core.fpu_double)} {int(core.mpu)} "
        f"{core.mpu_regions} {core.mpu_regions_secure} {core.sau_regions} {int(core.trustzone)} "
        f"{int(core.dsp)} {core.nvic_prio_bits} {core.num_irqs} "
        f"{int(core.vendor_systick_config)} {core.reset_clock_hz}\n"
    )


_DUMPERS = {
    "peripherals": _dump_peripherals,
    "registers": _dump_registers,
    "fields": _dump_fields,
    "regions": _dump_regions,
    "irqs": _dump_irqs,
    "peripheral_irqs": _dump_peripheral_irqs,
    "core": _dump_core,
    "core_peripherals": _dump_core_peripherals,
    "alternates": _dump_alternates,
}


def canonical_dumps(description: PartDescription) -> dict[str, str]:
    """The nine canonical text tables of @p description, keyed peripherals/registers/fields/
    regions/irqs/peripheral_irqs/core/core_peripherals/alternates."""
    return {name: _DUMPERS[name](description) for name in _TABLES}


def _sha256_text(text: str) -> str:
    return hashlib.sha256(text.encode()).hexdigest()


@dataclass(slots=True, frozen=True, kw_only=True)
class GoldenCounts:
    peripherals: int
    registers: int
    fields: int
    regions: int
    irqs: int
    aliases: int
    cross_rules: int
    patched_fields: int
    alternates: int
    core_registers: int


def compute_counts(description: PartDescription, report: PatchReport) -> GoldenCounts:
    """Item counts of @p description, plus @p report's cross_rules_added/fields_touched."""
    registers = sum(len(p.registers) for p in description.peripherals)
    fields = sum(len(r.fields) for p in description.peripherals for r in p.registers)
    aliases = sum(1 for p in description.peripherals if p.alias_of is not None)
    alternates = sum(len(p.alternates or []) for p in description.peripherals)
    core_registers = sum(len(p.registers) for p in description.core_peripherals)
    return GoldenCounts(
        peripherals=len(description.peripherals),
        registers=registers,
        fields=fields,
        regions=len(description.regions),
        irqs=len(description.irqs),
        aliases=aliases,
        cross_rules=report.cross_rules_added,
        patched_fields=report.fields_touched,
        alternates=alternates,
        core_registers=core_registers,
    )


def compute_golden(
    description: PartDescription, report: PatchReport, *, svd_sha256: str
) -> GoldenFile:
    """The golden JSON shape for @p description: part, svd_sha256, counts and per-table
    digests."""
    counts = compute_counts(description, report)
    dumps = canonical_dumps(description)
    tables = cast(GoldenTablesDict, {name: _sha256_text(text) for name, text in dumps.items()})
    return GoldenFile(
        part=description.part,
        svd_sha256=svd_sha256,
        counts=GoldenCountsDict(
            peripherals=counts.peripherals,
            registers=counts.registers,
            fields=counts.fields,
            regions=counts.regions,
            irqs=counts.irqs,
            aliases=counts.aliases,
            cross_rules=counts.cross_rules,
            patched_fields=counts.patched_fields,
            alternates=counts.alternates,
            core_registers=counts.core_registers,
        ),
        tables=tables,
    )


def load_golden(path: Path) -> GoldenFile:
    data = json.loads(path.read_text(encoding="utf-8"))
    if not isinstance(data, dict):
        raise ValueError(f"{path}: expected a JSON object")
    return cast(GoldenFile, data)


def write_golden(path: Path, golden: GoldenFile) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(golden, indent=2, sort_keys=True) + "\n", encoding="utf-8")


def dump_tables(directory: Path, description: PartDescription) -> None:
    """Writes each canonical table of @p description as <directory>/<table>.txt."""
    directory.mkdir(parents=True, exist_ok=True)
    for name, text in canonical_dumps(description).items():
        (directory / f"{name}.txt").write_text(text, encoding="utf-8")
