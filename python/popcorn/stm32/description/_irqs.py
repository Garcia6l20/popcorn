"""IRQ table: SVD interrupt values reconciled with the CMSIS IRQn_Type enum and the IRQ patch
rules, plus each peripheral's own IRQ numbers."""

import re
from collections.abc import Mapping, Sequence
from dataclasses import dataclass

from popcorn.stm32.description._errors import DescriptionError
from popcorn.stm32.description._model import IrqDesc, PeripheralIrq
from popcorn.stm32.description._patches import (
    LOCAL_IRQ_NAME_RE,
    IrqNameRule,
    PatchIrqs,
)
from popcorn.stm32.description._svd import SvdDevice

_COMMENT_RE = re.compile(r"/\*.*?\*/", re.DOTALL)
_ENUM_RE = re.compile(r"typedef\s+enum\s*\{(.*?)\}\s*IRQn_Type\s*;", re.DOTALL)
_DIRECTIVE_RE = re.compile(r"^\s*#\s*\w+", re.MULTILINE)
_NUMERIC_RE = re.compile(r"^-?(?:0[xX][0-9A-Fa-f]+|[0-9]+)$")


@dataclass(slots=True, frozen=True, kw_only=True)
class IrqTable:
    irqs: list[IrqDesc]
    by_peripheral: dict[str, list[int]]
    num_irqs: int
    notes: list[str]


def read_cmsis_irqs(text: str, *, file: str) -> dict[int, str]:
    """External IRQs of the IRQn_Type enum, number -> enumerator name with _IRQn, core entries
    (negative numbers) dropped. DescriptionError when the enum body contains a preprocessor
    directive (some headers use #if/#elif branches to name the same number differently per
    variant, and the last branch would otherwise silently win), when an enumerator aliases
    another name instead of a numeric value (NAME = OTHER_IRQn, seen in no installed header but
    not rejected by a bare value regex either), or when two different names claim one number."""
    stripped = _COMMENT_RE.sub(" ", text)
    match = _ENUM_RE.search(stripped)
    if match is None:
        raise DescriptionError(file, 0, "IRQn_Type", "a typedef enum { ... } IRQn_Type; block")
    body = match.group(1)
    if _DIRECTIVE_RE.search(body):
        raise DescriptionError(file, 0, "IRQn_Type", "no preprocessor directive in the enum body")

    result: dict[int, str] = {}
    for entry in body.split(","):
        entry = entry.strip()
        if not entry:
            continue
        name, sep, rhs = entry.partition("=")
        name = name.strip()
        rhs = rhs.strip()
        if not sep:
            raise DescriptionError(file, 0, f"IRQn_Type.{name}", "NAME = value")
        if not _NUMERIC_RE.match(rhs):
            raise DescriptionError(file, 0, f"IRQn_Type.{name}", "a numeric value, not an alias")
        value = int(rhs, 0)
        if value < 0:
            continue
        existing = result.get(value)
        if existing is not None and existing != name:
            raise DescriptionError(
                file, 0, f"IRQn_Type[{value}]", f"one name, has {existing} and {name}"
            )
        result[value] = name
    return result


def build_irq_table(
    svd: SvdDevice,
    cmsis: Mapping[int, str] | None,
    patches: Sequence[PatchIrqs],
    rzone_num: int | None,
    *,
    owners: Mapping[str, str | None] | None = None,
) -> IrqTable:
    """IrqTable of @p svd, reconciled against @p cmsis (None when no header was found) and
    @p patches (drop by SVD name, then add, then share), DescriptionError on a duplicate SVD
    number, an unknown drop or share name, a share to an unknown peripheral or to one that holds
    the number, an add on a number already in use, or a CMSIS number no SVD interrupt or patch
    add covers. A dropped number loses its SVD owner, only an add gives it one. `by_peripheral`
    keys an SVD peripheral's numbers by its name in @p owners, the map of `peripheral_owners`,
    or by its SVD name when @p owners lacks it, and leaves out a peripheral @p owners maps to
    None. An add keys its number by the peripheral it names, an add with no peripheral
    leaves its number unowned, and a share keys the number of the IRQ it names by its peripheral
    too, so two peripherals raise one line. A number of a peripheral @p owners maps to None that no
    kept peripheral or add owns raises DescriptionError keyed `peripherals.drop.<svd name>`: the
    patch drops it by `[irqs] drop`."""
    numbers: dict[int, str] = {}
    for peripheral in svd.peripherals:
        for number, name in peripheral.interrupts:
            existing = numbers.get(number)
            if existing is not None and existing != name:
                raise DescriptionError(
                    "svd", 0, f"irqs[{number}]", f"one name, has {existing} and {name}"
                )
            numbers[number] = name

    dropped: set[int] = set()
    for patch in patches:
        for name in patch.drop or []:
            matching = [n for n, nm in numbers.items() if nm == name]
            if not matching:
                raise DescriptionError("irqs", 0, f"drop.{name}", "a known SVD IRQ name")
            for number in matching:
                del numbers[number]
                dropped.add(number)

    for patch in patches:
        for add in patch.add or []:
            if add.number in numbers:
                raise DescriptionError("irqs", 0, f"add.{add.name}", "an unused IRQ number")
            numbers[add.number] = add.name

    if cmsis is not None:
        missing = sorted(set(cmsis) - set(numbers))
        if missing:
            names = ", ".join(f"{cmsis[n]}({n})" for n in missing)
            raise DescriptionError(
                "irqs", 0, "cmsis", f"an SVD interrupt or a patch add for {names}"
            )

    irqs = [
        IrqDesc(
            number=number,
            name=(
                cmsis[number]
                if cmsis is not None and number in cmsis
                else f"{numbers[number]}_IRQn"
            ),
        )
        for number in sorted(numbers)
    ]

    num_irqs = max(numbers) + 1 if numbers else 0
    notes: list[str] = []
    if rzone_num is not None and rzone_num != num_irqs:
        notes.append(f"rzone DnumInterrupts={rzone_num} differs from num_irqs={num_irqs}")

    owners = owners or {}
    by_peripheral: dict[str, list[int]] = {}
    for peripheral in svd.peripherals:
        owner = owners.get(peripheral.name, peripheral.name)
        if owner is None:
            continue
        held = by_peripheral.setdefault(owner, [])
        for number, _ in peripheral.interrupts:
            if number in numbers and number not in dropped:
                held.append(number)
    for patch in patches:
        for add in patch.add or []:
            if add.peripheral is not None:
                by_peripheral.setdefault(add.peripheral, []).append(add.number)
    for patch in patches:
        for share in patch.share or []:
            shared = [number for number, name in numbers.items() if name == share.name]
            if not shared:
                raise DescriptionError("irqs", 0, f"share.{share.name}", "a known IRQ name")
            if share.peripheral not in by_peripheral:
                raise DescriptionError(
                    "irqs", 0, f"share.{share.name}", f"a peripheral named {share.peripheral}"
                )
            held = by_peripheral[share.peripheral]
            for number in shared:
                if number in held:
                    raise DescriptionError(
                        "irqs",
                        0,
                        f"share.{share.name}",
                        f"a peripheral that does not hold {number}",
                    )
                held.append(number)
    owned = {number for held in by_peripheral.values() for number in held}
    for peripheral in svd.peripherals:
        if owners.get(peripheral.name, peripheral.name) is not None:
            continue
        for number, name in peripheral.interrupts:
            if number in numbers and number not in owned:
                raise DescriptionError(
                    "irqs",
                    0,
                    f"peripherals.drop.{peripheral.name}",
                    f"its IRQ {name} {number} dropped by [irqs] drop",
                )
    for name, peripheral_irqs in by_peripheral.items():
        by_peripheral[name] = sorted(set(peripheral_irqs))

    return IrqTable(irqs=irqs, by_peripheral=by_peripheral, num_irqs=num_irqs, notes=notes)


def local_irq_name(peripheral: str, global_name: str, *, lines: int) -> str:
    """The name of one IRQ line local to its peripheral, upper-case. `IRQ` names the only line of
    a peripheral, whatever its global name. A peripheral with several lines names a line after
    the global name without `_IRQn`: `IRQ` when that is the peripheral's own name, the rest after
    the `<peripheral>_` prefix when it has one, else the whole name, such as `EXTI9_5` or `FMC` on
    `EXTI`. @p peripheral is the peripheral's name in the description, @p global_name the CMSIS name
    of the line, such as `TIM1_UP_IRQn`, and @p lines how many lines the peripheral holds."""
    if lines == 1:
        return "IRQ"
    stem = global_name.removesuffix("_IRQn").upper()
    owner = peripheral.upper()
    if stem == owner:
        return "IRQ"
    if stem.startswith(f"{owner}_"):
        return stem[len(owner) + 1 :]
    return stem


def name_peripheral_irqs(
    peripheral: str,
    numbers: Sequence[int],
    global_names: Mapping[int, str],
    overrides: Mapping[int, str],
) -> list[PeripheralIrq]:
    """The lines of @p peripheral, one per number of @p numbers in that order, each named by
    local_irq_name from its entry in @p global_names, or by its entry in @p overrides. No number
    gives `[]`. DescriptionError keyed `peripherals.<peripheral>.irqs.<number>` for a name that
    is not `[A-Z_][A-Z0-9_]*` or that another line of the peripheral has."""
    lines: list[PeripheralIrq] = []
    taken: set[str] = set()
    for number in numbers:
        name = overrides.get(number)
        if name is None:
            name = local_irq_name(peripheral, global_names[number], lines=len(numbers))
        if LOCAL_IRQ_NAME_RE.fullmatch(name) is None or name in taken:
            raise DescriptionError(
                "irqs",
                0,
                f"peripherals.{peripheral}.irqs.{number}",
                "a name matching [A-Z_][A-Z0-9_]*, unique in the peripheral",
            )
        taken.add(name)
        lines.append(PeripheralIrq(number=number, name=name))
    return lines


def irq_name_overrides(
    rules: Mapping[str, Mapping[int, IrqNameRule]], by_peripheral: Mapping[str, Sequence[int]]
) -> dict[str, dict[int, str]]:
    """The `[irqs] names` @p rules, each as the name it gives by peripheral and number.
    DescriptionError in the file of the rule, keyed `irqs.names.<peripheral>.<number>`, for a
    rule whose peripheral or number @p by_peripheral lacks."""
    overrides: dict[str, dict[int, str]] = {}
    for peripheral, numbered in rules.items():
        for number, rule in numbered.items():
            if number not in by_peripheral.get(peripheral, ()):
                raise DescriptionError(
                    rule.file,
                    0,
                    f"irqs.names.{peripheral}.{number}",
                    f"a peripheral holding IRQ {number}",
                )
            overrides.setdefault(peripheral, {})[number] = rule.name
    return overrides
