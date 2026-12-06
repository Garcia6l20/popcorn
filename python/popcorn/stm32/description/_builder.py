"""Assembles an PartDescription from Sources: expand the SVD, read the db, the die IP identity of
the instances the package drops and the rzone, apply every patch, strip the peripheral prefix of
register names, build the IRQ table, then assemble core, regions and peripherals, GPIO alternate
functions, bonded pins and ADC channel pads included."""

import logging
import re
from collections.abc import Mapping, Sequence
from dataclasses import replace
from pathlib import Path

from popcorn.stm32.description._adc_banks import bank_b_pads, bonded_bank_b, unbonded_pads
from popcorn.stm32.description._cubemx import (
    DbIp,
    DbPart,
    Rzone,
    adc_pads,
    bonded_adc_channels,
    bonded_pins,
    instance_ips,
    read_gpio_alternates,
    read_part,
    read_rzone,
    read_rzone_facts,
)
from popcorn.stm32.description._errors import DescriptionError
from popcorn.stm32.description._irqs import (
    build_irq_table,
    irq_name_overrides,
    name_peripheral_irqs,
    read_cmsis_irqs,
)
from popcorn.stm32.description._model import (
    AdcPadDesc,
    AlternateDesc,
    CoreDesc,
    IrqDesc,
    PadRole,
    PartDescription,
    PeripheralDesc,
    PeripheralIrq,
)
from popcorn.stm32.description._patches import (
    PatchReport,
    PatchTarget,
    apply_alternate_adds,
    apply_alternate_drops,
    apply_patches,
    irq_name_rules,
    load_patches,
    peripheral_owners,
)
from popcorn.stm32.description._sources import (
    Sources,
    compute_source_digests,
    generator_string,
    read_db_part,
)
from popcorn.stm32.description._svd import expand_svd

_LOG = logging.getLogger("popcorn")
_GPIO_PORT_RE = re.compile(r"GPIO([A-Z])")
_DIGITS = "0123456789"


def resolve_ip(
    name: str,
    group: str,
    matched_ip: str | None,
    matched_version: str | None,
    real_ip_names: set[str],
) -> tuple[str, str]:
    if matched_ip is not None:
        return matched_ip, matched_version or ""
    fallback = group or name
    if fallback in real_ip_names:
        return name, ""
    return fallback, ""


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


def _has_field(peripheral: PeripheralDesc, register: str, field: str) -> bool:
    return any(
        r.name == register and any(f.name == field for f in r.fields) for r in peripheral.registers
    )


def apply_bonding(
    part: str,
    peripherals: Sequence[PeripheralDesc],
    bonded: Mapping[str, int],
    channels: Mapping[str, int],
) -> None:
    """Set `bonded` on each GPIO port of @p peripherals from @p bonded, a port letter to its pin
    mask, and `bonded_channels` on each ADC from @p channels, by instance name. An ADC whose `CR2`
    has `ADC_CFG` also gets `bonded_channels_b` from the bank B pad table of its IP version.

    @throws DescriptionError An ADC has `CR2.ADC_CFG` and its IP version has no bank B pad table.
    """
    for peripheral in peripherals:
        if peripheral.alias_of is not None:
            continue
        port = _GPIO_PORT_RE.fullmatch(peripheral.name)
        if port is not None:
            peripheral.bonded = bonded.get(port.group(1), 0)
        elif peripheral.ip == "ADC":
            peripheral.bonded_channels = channels.get(peripheral.name, 0)
            if _has_field(peripheral, "CR2", "ADC_CFG"):
                if not bank_b_pads(peripheral.ip_version):
                    raise DescriptionError(
                        part,
                        0,
                        f"{peripheral.name}.CR2.ADC_CFG",
                        f"a bank B pad table for the IP version {peripheral.ip_version}",
                    )
                peripheral.bonded_channels_b = bonded_bank_b(peripheral.ip_version, bonded)


def apply_adc_pads(
    part: str, peripherals: Sequence[PeripheralDesc], pads: Mapping[str, Sequence[AdcPadDesc]]
) -> None:
    """Set `channel_pins` on each ADC of @p peripherals: its pads in @p pads, an adc_pads result
    of the die's reference part, by instance name, the unbonded_pads of its IP version and, on an
    ADC whose `CR2` has `ADC_CFG`, the bank_b_pads of its IP version. Sorted by channel, then
    role, port and pin.

    @throws DescriptionError A table pad and a pin list pad of one channel and role differ.
    """
    order = list(PadRole)
    for peripheral in peripherals:
        if peripheral.alias_of is not None or peripheral.ip != "ADC":
            continue
        found = list(pads.get(peripheral.name, []))
        listed = {(pad.channel, pad.role): pad for pad in found}
        tables = [(PadRole.POSITIVE, unbonded_pads(peripheral.ip_version))]
        if _has_field(peripheral, "CR2", "ADC_CFG"):
            tables.append((PadRole.BANK_B, bank_b_pads(peripheral.ip_version)))
        for role, table in tables:
            for channel, (port, pin) in table.items():
                pad = AdcPadDesc(channel=channel, role=role, port=port, pin=pin)
                known = listed.get((channel, role))
                if known is None:
                    found.append(pad)
                elif known != pad:
                    raise DescriptionError(
                        part,
                        0,
                        f"{peripheral.name}.channel_pins.{channel}",
                        f"P{port}{pin}, the pad of RM0038 Table 41, not P{known.port}{known.pin}",
                    )
        peripheral.channel_pins = sorted(
            found, key=lambda p: (p.channel, order.index(p.role), p.port, p.pin)
        )


def _ancestors(name: str, derived_from: Mapping[str, str | None]) -> list[str]:
    chain: list[str] = []
    parent = derived_from.get(name)
    while parent is not None and parent not in chain:
        chain.append(parent)
        parent = derived_from.get(parent)
    return chain


def _read_rzone_source(sources: Sources) -> Rzone:
    if sources.rzone is not None:
        return read_rzone(sources.rzone.read_bytes(), file=str(sources.rzone))
    if sources.rzone_facts is not None:
        return read_rzone_facts(sources.rzone_facts.read_bytes(), file=str(sources.rzone_facts))
    raise DescriptionError(sources.part, 0, "rzone", "an rzone file or an rzone facts file")


def _die_ips(sources: Sources) -> list[DbIp]:
    donors: dict[Path, DbPart] = {}
    ips: list[DbIp] = []
    for instance, path in sources.die_ip.items():
        donor = donors.get(path)
        if donor is None:
            donor = donors[path] = read_part(path.read_bytes(), file=str(path))
        found = [ip for ip in donor.ips if ip.instance == instance]
        if not found:
            raise DescriptionError(str(path), 0, f"Mcu.IP.{instance}", "an IP of this instance")
        ips.append(found[0])
    return ips


def build_description(sources: Sources) -> PartDescription:
    """PartDescription assembled from @p sources."""
    description, _ = build_description_with_report(sources)
    return description


def build_description_with_report(sources: Sources) -> tuple[PartDescription, PatchReport]:
    """@ref build_description's PartDescription, paired with the PatchReport of every rule
    apply_patches applied while assembling it."""
    svd = expand_svd(sources.svd.read_bytes(), file=str(sources.svd))
    db_part = read_db_part(sources.mcu_db, sources.part)
    rzone = _read_rzone_source(sources)
    cmsis = (
        read_cmsis_irqs(
            sources.cmsis_header.read_text(encoding="utf-8"), file=str(sources.cmsis_header)
        )
        if sources.cmsis_header is not None
        else None
    )

    svd_names = {p.name for p in svd.peripherals}
    joined = replace(db_part, ips=[*db_part.ips, *_die_ips(sources)])
    db_ips = {ip.instance: ip for ip in joined.ips}
    ip_map = instance_ips(joined, svd_names, {})
    real_ip_names = {ip.name for ip in db_ips.values()}

    peripherals: list[PeripheralDesc] = []
    for sp in svd.peripherals:
        matched = ip_map.get(sp.name)
        ip, ip_version = resolve_ip(
            sp.name,
            sp.group,
            matched.name if matched is not None else None,
            matched.version if matched is not None else None,
            real_ip_names,
        )
        peripherals.append(
            PeripheralDesc(
                name=sp.name,
                ip=ip,
                ip_version=ip_version,
                base=sp.base,
                size=sp.size,
                registers=sp.registers,
                cross_rules=[],
                irqs=[PeripheralIrq(number=number, name=name) for number, name in sp.interrupts],
            )
        )

    core = CoreDesc(
        cpu=svd.cpu.name,
        revision=svd.cpu.revision,
        fpu=svd.cpu.fpu_present,
        fpu_double=rzone.processor.fpu == "DP_FPU",
        mpu=svd.cpu.mpu_present,
        mpu_regions=max(rzone.processor.mpu_regions - rzone.processor.sec_mpu_regions, 0),
        mpu_regions_secure=rzone.processor.sec_mpu_regions,
        sau_regions=rzone.processor.sau_regions,
        trustzone=rzone.processor.tz,
        dsp=rzone.processor.dsp,
        nvic_prio_bits=svd.cpu.nvic_prio_bits,
        num_irqs=0,
        vendor_systick_config=svd.cpu.vendor_systick_config,
        reset_clock_hz=0,
    )

    raw_irqs: dict[int, IrqDesc] = {}
    for sp in svd.peripherals:
        for number, name in sp.interrupts:
            raw_irqs.setdefault(number, IrqDesc(number=number, name=name))

    target = PatchTarget(
        peripherals=peripherals,
        irqs=list(raw_irqs.values()),
        core=core,
        db_ips=db_ips,
        regions=rzone.regions,
        db_part=db_part,
    )
    loaded_patches = load_patches(
        sources.patches, part=sources.part, svd_name=sources.svd.name, db_part=db_part
    )
    report = apply_patches(loaded_patches, target)

    derived_from = {sp.name: sp.derived_from for sp in svd.peripherals}
    for peripheral in target.peripherals:
        bare_register_names(peripheral, _ancestors(peripheral.name, derived_from))

    patch_irqs = [loaded.patch.irqs for loaded in loaded_patches if loaded.patch.irqs is not None]
    irq_table = build_irq_table(
        svd,
        cmsis,
        patch_irqs,
        rzone.processor.num_interrupts,
        owners=peripheral_owners(loaded_patches),
    )

    global_names = {irq.number: irq.name for irq in irq_table.irqs}
    overrides = irq_name_overrides(irq_name_rules(loaded_patches), irq_table.by_peripheral)
    for peripheral in target.peripherals:
        peripheral.irqs = name_peripheral_irqs(
            peripheral.name,
            irq_table.by_peripheral.get(peripheral.name, []),
            global_names,
            overrides.get(peripheral.name, {}),
        )

    target.core.num_irqs = irq_table.num_irqs

    alternates: dict[str, list[AlternateDesc]] = {}
    if sources.gpio_modes is None:
        _LOG.warning(
            "%s: no CubeMX GPIO modes file, GPIO ports carry no alternate functions", sources.part
        )
    else:
        alternates = read_gpio_alternates(
            sources.gpio_modes.read_bytes(), file=str(sources.gpio_modes), pins=db_part.pins
        )
        if not alternates:
            _LOG.warning(
                "%s: the CubeMX GPIO modes file selects no alternate function by AF number, as "
                "AFIO remapping parts do, GPIO ports carry no alternate functions",
                sources.part,
            )
        for peripheral in target.peripherals:
            port = _GPIO_PORT_RE.fullmatch(peripheral.name)
            if alternates and port is not None and peripheral.alias_of is None:
                peripheral.alternates = alternates.get(port.group(1), [])
    report.alternates_dropped = apply_alternate_drops(loaded_patches, target.peripherals)
    if db_part.pins:
        apply_bonding(
            sources.part, target.peripherals, bonded_pins(db_part), bonded_adc_channels(db_part)
        )
        reference = (
            db_part
            if sources.pad_reference is None or sources.pad_reference == sources.mcu_db
            else read_part(sources.pad_reference.read_bytes(), file=str(sources.pad_reference))
        )
        apply_adc_pads(sources.part, target.peripherals, adc_pads(reference))
    if alternates:
        report.alternates_added = apply_alternate_adds(loaded_patches, target.peripherals)

    description = PartDescription(
        part=sources.part,
        generator=generator_string(),
        sources=compute_source_digests(sources),
        core=target.core,
        core_peripherals=[],
        regions=target.regions,
        peripherals=target.peripherals,
        irqs=irq_table.irqs,
    )
    return description, report
