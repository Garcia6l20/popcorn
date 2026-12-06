"""Layers of a description's `core_peripherals`: headers in the line, blocks in the family."""

import json
import lzma
from collections.abc import Callable
from typing import Any, cast

import pytest
from popcorn.stm32.description._errors import DescriptionError
from popcorn.stm32.description._layers import TOP_KEYS, compose, dump, factor

LINE = "STM32T001xx"
FIRST = "STM32T001AAAx"
SECOND = "STM32T001BBBx"
LIMIT = 1 << 20


def _peripheral(name: str, base: int, register: str) -> dict[str, Any]:
    return {
        "name": name,
        "base": base,
        "registers": [{"name": register, "offset": 0}],
        "cross_rules": [],
        "irqs": [],
    }


def _core_list() -> list[dict[str, Any]]:
    return [_peripheral("NVIC", 0xE000E100, "ISER0"), _peripheral("SYST", 0xE000E010, "CSR")]


def _description(
    part: str, core_peripherals: list[dict[str, Any]], instances: str = "AB"
) -> dict[str, Any]:
    values: dict[str, Any] = {
        "schema_version": 4,
        "part": part,
        "generator": "hand-written",
        "sources": {},
        "core": {"cpu": "CM33"},
        "core_peripherals": core_peripherals,
        "regions": [],
        "peripherals": [
            _peripheral(name, 0x4000_0000 + 0x400 * ord(name), f"R{name}") for name in instances
        ],
        "irqs": [],
    }
    return {key: values[key] for key in TOP_KEYS}


def _decode(files: dict[str, bytes], suffix: str) -> dict[str, Any]:
    name = next(name for name in files if name.endswith(suffix))
    return cast(dict[str, Any], json.loads(lzma.decompress(files[name])))


def _compose(files: dict[str, bytes], name: str, limit: int = LIMIT) -> dict[str, Any]:
    return compose(
        name,
        _decode(files, ".parts.json.xz"),
        _decode(files, ".line.json.xz"),
        _decode(files, ".blocks.json.xz"),
        limit=limit,
    )


def _descriptions() -> dict[str, dict[str, Any]]:
    return {
        FIRST: _description(FIRST, _core_list()),
        SECOND: _description(SECOND, _core_list(), "B"),
    }


def test_core_peripherals_compose_back_byte_equal_for_every_part() -> None:
    descriptions = _descriptions()
    files = factor(descriptions, {LINE: FIRST})
    for name, description in descriptions.items():
        assert dump(_compose(files, name)) == dump(description)


def test_the_line_holds_the_core_headers_and_no_delta_holds_them() -> None:
    files = factor(_descriptions(), {LINE: FIRST})
    line = _decode(files, ".line.json.xz")
    assert [header["name"] for header in line["core_peripherals"]] == ["NVIC", "SYST"]
    assert all(
        "block" in header and "registers" not in header for header in line["core_peripherals"]
    )
    deltas = _decode(files, ".parts.json.xz")["parts"]
    assert all("core_peripherals" not in delta for delta in deltas.values())
    blocks = _decode(files, ".blocks.json.xz")["blocks"]
    assert {header["block"] for header in line["core_peripherals"]} <= set(blocks)


@pytest.mark.parametrize(("list_key", "name"), [("peripherals", "B"), ("core_peripherals", "SYST")])
def test_a_peripheral_without_cross_rules_is_refused_naming_its_list(
    list_key: str, name: str
) -> None:
    description = _description(FIRST, _core_list())
    del description[list_key][-1]["cross_rules"]
    with pytest.raises(DescriptionError) as excinfo:
        factor({FIRST: description}, {LINE: FIRST})
    assert (excinfo.value.file, excinfo.value.key) == (FIRST, f"{list_key}.{name}")


def test_a_core_block_equal_to_a_vendor_block_is_stored_once() -> None:
    shared = _description(FIRST, [_peripheral("NVIC", 0xE000E100, "RA")], "A")
    shared["peripherals"][0]["name"] = "A"
    shared["peripherals"][0]["base"] = 0x4000_0000
    files = factor({FIRST: shared}, {LINE: FIRST})
    line = _decode(files, ".line.json.xz")
    assert line["core_peripherals"][0]["block"] == line["peripherals"][0]["block"]
    assert len(_decode(files, ".blocks.json.xz")["blocks"]) == 1
    assert dump(_compose(files, FIRST)) == dump(shared)


def _shorter(core: list[dict[str, Any]]) -> None:
    core.pop()


def _reordered(core: list[dict[str, Any]]) -> None:
    core.reverse()


def _moved(core: list[dict[str, Any]]) -> None:
    core[0]["base"] = 0xE000_E200


def _repacked(core: list[dict[str, Any]]) -> None:
    core[0]["registers"][0]["offset"] = 4


@pytest.mark.parametrize(
    "change", [_shorter, _reordered, _moved, _repacked], ids=["shorter", "order", "header", "block"]
)
def test_a_part_whose_core_list_differs_from_its_line_is_refused(
    change: Callable[[list[dict[str, Any]]], None],
) -> None:
    other = _core_list()
    change(other)
    descriptions = _descriptions() | {SECOND: _description(SECOND, other, "B")}
    with pytest.raises(DescriptionError) as excinfo:
        factor(descriptions, {LINE: FIRST})
    assert (excinfo.value.file, excinfo.value.key) == (SECOND, "core_peripherals")


def test_a_delta_carrying_core_peripherals_is_refused_by_compose() -> None:
    files = factor(_descriptions(), {LINE: FIRST})
    parts = _decode(files, ".parts.json.xz")
    parts["parts"][SECOND]["core_peripherals"] = []
    with pytest.raises(DescriptionError) as excinfo:
        compose(
            SECOND,
            parts,
            _decode(files, ".line.json.xz"),
            _decode(files, ".blocks.json.xz"),
            limit=LIMIT,
        )
    assert excinfo.value.key == f"parts.{SECOND}.core_peripherals"


def test_a_line_without_core_peripherals_is_refused_by_compose() -> None:
    files = factor(_descriptions(), {LINE: FIRST})
    line = _decode(files, ".line.json.xz")
    del line["core_peripherals"]
    with pytest.raises(DescriptionError) as excinfo:
        compose(
            FIRST,
            _decode(files, ".parts.json.xz"),
            line,
            _decode(files, ".blocks.json.xz"),
            limit=LIMIT,
        )
    assert excinfo.value.expected == "a line layer"


def test_a_missing_or_tampered_core_block_is_refused_by_compose() -> None:
    files = factor(_descriptions(), {LINE: FIRST})
    line = _decode(files, ".line.json.xz")
    key = line["core_peripherals"][0]["block"]
    blocks = _decode(files, ".blocks.json.xz")
    kept: dict[str, Any] = blocks["blocks"]
    missing: dict[str, Any] = {**blocks, "blocks": {k: v for k, v in kept.items() if k != key}}
    tampered: dict[str, Any] = {
        **blocks,
        "blocks": {**kept, key: {"registers": [], "cross_rules": []}},
    }
    for family in (missing, tampered):
        with pytest.raises(DescriptionError) as excinfo:
            compose(FIRST, _decode(files, ".parts.json.xz"), line, family, limit=LIMIT)
        assert excinfo.value.key == f"blocks.{key}"


def test_the_composition_cap_counts_the_core_peripherals() -> None:
    padded = _peripheral("NVIC", 0xE000E100, "ISER0")
    padded["registers"][0]["pad"] = "x" * 5000
    plain_text = dump(_compose(factor({FIRST: _description(FIRST, [])}, {LINE: FIRST}), FIRST))
    heavy_files = factor({FIRST: _description(FIRST, [padded])}, {LINE: FIRST})
    limit = len(plain_text) + 1000
    assert len(dump(_compose(heavy_files, FIRST))) > limit
    with pytest.raises(DescriptionError) as excinfo:
        _compose(heavy_files, FIRST, limit=limit)
    assert excinfo.value.expected == f"a composed description of at most {limit} bytes"
    _compose(heavy_files, FIRST, limit=LIMIT)
