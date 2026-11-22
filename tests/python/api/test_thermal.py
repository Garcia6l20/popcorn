"""The die temperature of the machine: `thermal=`, `m.analog.temperature` and the DTS alias."""

from pathlib import Path

import popcorn
import pytest
from popcorn.board import ThermalOptions
from popcorn.units import us

PREBUILT = Path(__file__).parents[2] / "firmware" / "periph" / "prebuilt"
PARTS = (
    ("STM32U575QGIx", PREBUILT / "rcc_ll.elf"),
    ("STM32H573AIIx", PREBUILT / "h573" / "rcc_ll.elf"),
    ("STM32L476RCTx", PREBUILT / "l476" / "l4_rcc_ll.elf"),
    ("STM32L152RETx", PREBUILT / "l152xe" / "l1_rcc_ll.elf"),
)


def machine(part: str, elf: Path, thermal: ThermalOptions | None = None) -> popcorn.Machine:
    description = popcorn.MachineDescription(part=part, images=[popcorn.Elf(elf)], thermal=thermal)
    m = description.machine()
    m.reset()
    return m


@pytest.mark.parametrize(("part", "elf"), PARTS)
def test_the_die_temperature_defaults_to_30_degrees_on_every_part(part: str, elf: Path) -> None:
    assert machine(part, elf).analog.temperature == 30.0


@pytest.mark.parametrize(("part", "elf"), PARTS)
def test_the_thermal_option_sets_the_initial_die_temperature(part: str, elf: Path) -> None:
    m = machine(part, elf, ThermalOptions(die_c=-40.5))
    assert m.analog.temperature == -40.5
    m.analog.temperature = 85
    assert m.analog.temperature == 85.0
    m.reset(popcorn.ResetKind.SOFTWARE)
    assert m.analog.temperature == 85.0
    m.power_cycle()
    assert m.analog.temperature == -40.5


@pytest.mark.parametrize("bad", [-273.15, -300.0, 200.5, float("inf"), float("nan")])
def test_a_temperature_out_of_range_raises_and_changes_nothing(bad: float) -> None:
    part, elf = PARTS[0]
    m = machine(part, elf)
    m.analog.temperature = 60.0
    with pytest.raises(ValueError, match="temperature"):
        m.analog.temperature = bad
    assert m.analog.temperature == 60.0


def test_a_bad_type_or_option_is_refused() -> None:
    part, elf = PARTS[0]
    m = machine(part, elf)
    with pytest.raises(TypeError):
        m.analog.temperature = True
    with pytest.raises(TypeError):
        m.analog.temperature = "30"  # pyright: ignore[reportAttributeAccessIssue]
    with pytest.raises(ValueError, match="die_c"):
        machine(part, elf, ThermalOptions(die_c=500.0))


def test_the_dts_alias_reads_and_writes_the_same_value() -> None:
    part, elf = PARTS[1]
    m = machine(part, elf)
    assert m.periph.DTS.temperature == 30.0
    m.periph.DTS.temperature = 105.0
    assert m.analog.temperature == 105.0
    m.analog.temperature = 20.0
    assert m.periph.DTS.temperature == 20.0


def test_a_peripheral_that_is_not_the_dts_has_no_temperature() -> None:
    part, elf = PARTS[1]
    m = machine(part, elf)
    with pytest.raises(AttributeError):
        _ = m.periph.RCC.temperature
    with pytest.raises(AttributeError, match="DTS"):
        _ = machine(*PARTS[2]).periph.DTS


async def test_the_temperature_is_set_from_a_posted_call_at_its_time() -> None:
    part, elf = PARTS[0]
    m = machine(part, elf)
    m.reg.pc = m.sym("idle")
    seen: list[float] = []

    def body() -> None:
        m.analog.temperature = 44.0
        seen.append(m.analog.temperature)

    m.loop.post(body, at=m.time + us(5))
    await m.run(for_=us(10))
    assert seen == [44.0]
    assert m.analog.temperature == 44.0


def test_the_snapshot_carries_the_die_temperature() -> None:
    part, elf = PARTS[1]
    m = machine(part, elf)
    m.analog.temperature = 77.25
    snapshot = m.snapshot()
    m.analog.temperature = 10.0
    m.restore(snapshot)
    assert m.analog.temperature == 77.25
