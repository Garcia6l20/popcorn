"""Register name stripping shared by the part builder and the core pass."""

from collections.abc import Mapping, Sequence

from popcorn.stm32.description._model import PeripheralDesc

_DIGITS = "0123456789"


def _name_prefixes(name: str) -> set[str]:
    parts = [name, *name.split("_")]
    return {*parts, *(part.rstrip(_DIGITS) for part in parts)}


def bare_register_names(peripheral: PeripheralDesc, ancestors: Sequence[str]) -> dict[str, str]:
    """Strips the prefix SVD names carry, such as `TIM1_` in `TIM1_CR1`, from the registers of
    @p peripheral in place, keeping the SVD name as an alias. A prefix is the IP name, or the
    instance name, one of its `_` parts, either without trailing digits, of the peripheral, of
    the peripheral it aliases or of one of @p ancestors, the instances it derives from. A
    register keeps its name when the bare one is no identifier or names another register.
    `alternate_of` and cross rules follow. Returns the renames, SVD name to bare name."""
    owners = [peripheral.name, *ancestors, *([peripheral.alias_of] if peripheral.alias_of else [])]
    candidates = {peripheral.ip}.union(*(_name_prefixes(owner) for owner in owners)) - {""}
    prefixes = sorted(candidates, key=lambda prefix: (-len(prefix), prefix))
    taken = {register.name for register in peripheral.registers}
    renames: dict[str, str] = {}
    for register in peripheral.registers:
        for prefix in prefixes:
            bare = register.name.removeprefix(f"{prefix}_")
            if bare != register.name and bare.isidentifier() and bare not in taken:
                renames[register.name] = bare
                taken.add(bare)
                break
    for register in peripheral.registers:
        bare = renames.get(register.name)
        if bare is not None:
            register.aliases = [*(register.aliases or []), register.name]
            register.name = bare
        if register.alternate_of is not None:
            register.alternate_of = renames.get(register.alternate_of, register.alternate_of)
    for rule in peripheral.cross_rules:
        rule.reg = renames.get(rule.reg, rule.reg)
        rule.target_reg = renames.get(rule.target_reg, rule.target_reg)
    return renames


def ancestors(name: str, derived_from: Mapping[str, str | None]) -> list[str]:
    """The instances @p name derives from, nearest first, from the `derivedFrom` map
    @p derived_from."""
    chain: list[str] = []
    parent = derived_from.get(name)
    while parent is not None and parent not in chain:
        chain.append(parent)
        parent = derived_from.get(parent)
    return chain
