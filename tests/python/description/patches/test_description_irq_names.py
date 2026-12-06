"""Local IRQ names: the naming rule, the post-conditions and the `[irqs] names` patch rule."""

from dataclasses import replace
from pathlib import Path

import pytest
from popcorn.stm32.description._builder import build_description
from popcorn.stm32.description._errors import DescriptionError, MissingSource
from popcorn.stm32.description._irqs import (
    irq_name_overrides,
    local_irq_name,
    name_peripheral_irqs,
)
from popcorn.stm32.description._model import PartDescription
from popcorn.stm32.description._patches import irq_name_rules, load_patches, read_patch
from popcorn.stm32.description._sources import Sources, find_sources

RULES = {"TIM1": {24: "BRK"}}


@pytest.mark.parametrize(
    ("peripheral", "global_name", "lines", "expected"),
    [
        ("USART1", "USART1_IRQn", 1, "IRQ"),
        ("ADC1", "ADC1_2_IRQn", 1, "IRQ"),
        ("TIM15", "TIM1_BRK_TIM15_IRQn", 1, "IRQ"),
        ("RTC", "RTC_IRQn", 2, "IRQ"),
        ("RTC", "RTC_S_IRQn", 2, "S"),
        ("TIM1", "TIM1_TRG_COM_IRQn", 4, "TRG_COM"),
        ("GPDMA1", "GPDMA1_Channel12_IRQn", 16, "CHANNEL12"),
        ("EXTI", "EXTI9_5_IRQn", 9, "EXTI9_5"),
        ("EXTI", "FMC_IRQn", 14, "FMC"),
        ("EXTI", "RTC_Alarm_IRQn", 9, "RTC_ALARM"),
        ("I2C4", "I2C4_ER_IRQn", 2, "ER"),
    ],
)
def test_the_rule_names_a_line_from_its_global_name_and_the_line_count(
    peripheral: str, global_name: str, lines: int, expected: str
) -> None:
    assert local_irq_name(peripheral, global_name, lines=lines) == expected


def test_a_peripheral_without_lines_has_no_names() -> None:
    assert name_peripheral_irqs("CORDIC", [], {}, {}) == []


def test_lines_come_in_the_order_of_the_numbers() -> None:
    names = {5: "TIM1_UP_IRQn", 3: "TIM1_BRK_IRQn"}
    lines = name_peripheral_irqs("TIM1", [5, 3], names, {})
    assert [(line.number, line.name) for line in lines] == [(5, "UP"), (3, "BRK")]


def test_an_override_replaces_the_name_the_rule_gives() -> None:
    names = {24: "TIM1_BRK_TIM15_IRQn", 27: "TIM1_CC_IRQn"}
    lines = name_peripheral_irqs("TIM1", [24, 27], names, {24: "BRK"})
    assert [(line.number, line.name) for line in lines] == [(24, "BRK"), (27, "CC")]


def test_two_lines_with_one_name_are_refused_with_the_line_in_the_key() -> None:
    names = {1: "TIM1_UP_IRQn", 2: "TIM1_UP_IRQn"}
    with pytest.raises(DescriptionError) as excinfo:
        name_peripheral_irqs("TIM1", [1, 2], names, {})
    assert excinfo.value.key == "peripherals.TIM1.irqs.2"
    assert excinfo.value.expected == "a name matching [A-Z_][A-Z0-9_]*, unique in the peripheral"


@pytest.mark.parametrize("name", ["1ST", "", "A-B", "a"])
def test_a_name_outside_the_alphabet_is_refused(name: str) -> None:
    with pytest.raises(DescriptionError) as excinfo:
        name_peripheral_irqs("TIM1", [1, 2], {1: "TIM1_UP_IRQn", 2: "TIM1_CC_IRQn"}, {2: name})
    assert excinfo.value.key == "peripherals.TIM1.irqs.2"


def test_a_global_name_whose_rest_starts_with_a_digit_is_refused() -> None:
    with pytest.raises(DescriptionError) as excinfo:
        name_peripheral_irqs("TIM1", [1, 2], {1: "TIM1_1ST_IRQn", 2: "TIM1_CC_IRQn"}, {})
    assert excinfo.value.key == "peripherals.TIM1.irqs.1"


def _write(tmp_path: Path, body: str, name: str = "patch.toml") -> Path:
    path = tmp_path / name
    path.write_text(f'format = 1\n[match]\nparts = ["TOY*"]\n{body}', encoding="utf-8")
    return path


def _rule(peripheral: str = "TIM1", number: int = 24, name: str = "BRK") -> str:
    return (
        f'[irqs]\nnames = [{{ peripheral = "{peripheral}", number = {number}, name = "{name}" }}]\n'
    )


def test_a_names_rule_loads_with_its_peripheral_number_and_name(tmp_path: Path) -> None:
    names = read_patch(_write(tmp_path, _rule())).irqs
    assert names is not None and names.names is not None
    assert [(r.peripheral, r.number, r.name) for r in names.names] == [("TIM1", 24, "BRK")]


@pytest.mark.parametrize("name", ["brk", "1ST", "A B", ""])
def test_a_names_rule_outside_the_alphabet_is_refused_at_load(tmp_path: Path, name: str) -> None:
    with pytest.raises(DescriptionError) as excinfo:
        read_patch(_write(tmp_path, _rule(name=name)))
    assert excinfo.value.key == "irqs.names[0].name"


def test_one_rule_per_peripheral_and_number_across_two_files(tmp_path: Path) -> None:
    first = _write(tmp_path, _rule(), "a.toml")
    second = _write(tmp_path, _rule(name="UP"), "b.toml")
    loaded = load_patches([first, second], part="TOY1", svd_name="toy.svd")
    with pytest.raises(DescriptionError) as excinfo:
        irq_name_rules(loaded)
    assert excinfo.value.key == "irqs.names[0]"
    assert excinfo.value.file == str(second)
    assert str(first) in excinfo.value.expected


def test_rules_are_collected_by_peripheral_and_number(tmp_path: Path) -> None:
    body = (
        '[irqs]\nnames = [{ peripheral = "TIM1", number = 24, name = "BRK" },'
        ' { peripheral = "TIM1", number = 25, name = "UP" }]\n'
    )
    path = _write(tmp_path, body)
    rules = irq_name_rules(load_patches([path], part="TOY1", svd_name="toy.svd"))
    assert {p: {n: r.name for n, r in by.items()} for p, by in rules.items()} == {
        "TIM1": {24: "BRK", 25: "UP"}
    }
    assert rules["TIM1"][24].file == str(path)


def test_a_rule_naming_a_peripheral_without_the_number_is_refused_in_its_file(
    tmp_path: Path,
) -> None:
    path = _write(tmp_path, _rule("TIM1", 99))
    rules = irq_name_rules(load_patches([path], part="TOY1", svd_name="toy.svd"))
    with pytest.raises(DescriptionError) as excinfo:
        irq_name_overrides(rules, {"TIM1": [24]})
    assert excinfo.value.key == "irqs.names.TIM1.99"
    assert excinfo.value.file == str(path)


def test_a_rule_naming_an_unknown_peripheral_is_refused(tmp_path: Path) -> None:
    path = _write(tmp_path, _rule("NOPE", 24))
    rules = irq_name_rules(load_patches([path], part="TOY1", svd_name="toy.svd"))
    with pytest.raises(DescriptionError) as excinfo:
        irq_name_overrides(rules, {"TIM1": [24]})
    assert excinfo.value.key == "irqs.names.NOPE.24"


def test_a_rule_holding_the_number_becomes_an_override(tmp_path: Path) -> None:
    rules = irq_name_rules(
        load_patches([_write(tmp_path, _rule())], part="TOY1", svd_name="toy.svd")
    )
    assert irq_name_overrides(rules, {"TIM1": [24, 25]}) == RULES


def _sources(part: str) -> Sources:
    try:
        return find_sources(part)
    except MissingSource as exc:
        pytest.skip(f"{part} sources not found: {exc}")


def _lines(description: PartDescription, name: str) -> list[tuple[int, str]]:
    peripheral = next(p for p in description.peripherals if p.name == name)
    return [(line.number, line.name) for line in peripheral.irqs]


@pytest.mark.timeout(120)
def test_an_l4_build_names_tim1_by_rule_file_and_each_line_sharing_owner_by_irq() -> None:
    description = build_description(_sources("STM32L476RETx"))
    assert _lines(description, "TIM1") == [(24, "BRK"), (25, "UP"), (26, "TRG_COM"), (27, "CC")]
    assert _lines(description, "TIM15") == [(24, "IRQ")]
    assert _lines(description, "ADC1") == [(18, "IRQ")]
    assert _lines(description, "DAC1") == [(54, "IRQ")]


@pytest.mark.timeout(120)
def test_an_h563_build_names_i3c_by_rule_file_and_rtc_by_the_rule(h573_sources: Sources) -> None:
    description = build_description(h573_sources)
    assert _lines(description, "I3C") == [(123, "EV"), (124, "ER")]
    assert _lines(description, "RTC") == [(2, "IRQ"), (3, "S")]
    assert _lines(description, "GPDMA1")[0] == (27, "CHANNEL0")


@pytest.mark.timeout(120)
def test_a_build_refuses_a_rule_for_a_number_the_peripheral_lacks(
    tmp_path: Path, h573_sources: Sources
) -> None:
    path = tmp_path / "zz_names.toml"
    path.write_text(
        f'format = 1\n[match]\nparts = ["STM32H573*"]\n{_rule("I3C", 5, "X")}', encoding="utf-8"
    )
    with pytest.raises(DescriptionError) as excinfo:
        build_description(replace(h573_sources, patches=[*h573_sources.patches, path]))
    assert excinfo.value.key == "irqs.names.I3C.5"
    assert excinfo.value.file == str(path)


@pytest.mark.timeout(120)
def test_a_build_refuses_two_files_naming_one_peripheral_and_number(
    tmp_path: Path, h573_sources: Sources
) -> None:
    paths: list[Path] = []
    for name in ("zz_names_a.toml", "zz_names_b.toml"):
        path = tmp_path / name
        path.write_text(
            f'format = 1\n[match]\nparts = ["STM32H573*"]\n{_rule("TIM1", 41, "BRK")}',
            encoding="utf-8",
        )
        paths.append(path)
    with pytest.raises(DescriptionError) as excinfo:
        build_description(replace(h573_sources, patches=[*h573_sources.patches, *paths]))
    assert excinfo.value.key == "irqs.names[0]"
    assert excinfo.value.file == str(paths[1])
