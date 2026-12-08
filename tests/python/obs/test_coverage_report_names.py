"""C++ names in the gcovr JSON and Cobertura reports: signatures, aliases and C names."""

from __future__ import annotations

import asyncio
import json
import xml.etree.ElementTree as ElementTree
from pathlib import Path

import popcorn
import pytest
from popcorn.coverage.report import (
    FunctionRecord,
    _names,
    parse_lcov,
    render_cobertura,
    render_gcovr_json,
)
from popcorn.coverage.report._names import demangled, is_alias, merge_aliases, split_signature

ROOT = Path(__file__).parents[3]
ELF = ROOT / "tests" / "firmware" / "image" / "prebuilt" / "cxx-names-debug.elf"

C1 = "_ZN3app6widgetC1Em"
C2 = "_ZN3app6widgetC2Em"
D0 = "_ZN3app6widgetD0Ev"
D1 = "_ZN3app6widgetD1Ev"
D2 = "_ZN3app6widgetD2Ev"
CI1 = "_ZN3app3FooCI1Ev"
CI2 = "_ZN3app3FooCI2Ev"


def record(name: str, start: int = 87, end: int | None = 88, hits: int = 1) -> FunctionRecord:
    return FunctionRecord(name, start, end, hits)


def lcov(*functions: FunctionRecord, path: str = "src/w.cpp") -> str:
    lines = ["TN:", f"SF:{path}"]
    lines += [f"FN:{f.start},{f.end},{f.name}" for f in functions]
    lines += [f"FNDA:{f.hits},{f.name}" for f in functions]
    lines += ["DA:87,1", "end_of_record", ""]
    return "\n".join(lines)


def test_the_real_names_demangle_to_the_text_the_tests_use() -> None:
    assert demangled(C1) == "app::widget::widget(unsigned long)"
    assert demangled(D0) == "app::widget::~widget()"
    assert demangled("_ZN3app5scaleEm") == "app::scale(unsigned long)"
    assert demangled("c_twice") == "c_twice"
    assert demangled("_Zzzz") == "_Zzzz"


@pytest.mark.parametrize(
    ("text", "name", "signature"),
    [
        (
            "app::widget::operator()(unsigned long)",
            "app::widget::operator()",
            "(unsigned long)",
        ),
        (
            "unsigned long app::clamp<unsigned long>(unsigned long)",
            "unsigned long app::clamp<unsigned long>",
            "(unsigned long)",
        ),
        (
            "app::widget::operator unsigned long() const",
            "app::widget::operator unsigned long",
            "() const",
        ),
        (
            "checked(unsigned long, unsigned long) [clone .part.0]",
            "checked",
            "(unsigned long, unsigned long) [clone .part.0]",
        ),
        ("f()::{lambda()#1}::operator()() const", "f()::{lambda()#1}::operator()", "() const"),
        (
            "(anonymous namespace)::hide(unsigned long)",
            "(anonymous namespace)::hide",
            "(unsigned long)",
        ),
        ("(anonymous namespace)::x", "(anonymous namespace)::x", ""),
        ("app::counter::ticks", "app::counter::ticks", ""),
        ("main", "main", ""),
        ("app::Foo::operator<<(int)", "app::Foo::operator<<", "(int)"),
        ("operator delete[](void*)", "operator delete[]", "(void*)"),
        (
            'std::literals::chrono_literals::operator"" ms(unsigned long long)',
            'std::literals::chrono_literals::operator"" ms',
            "(unsigned long long)",
        ),
        ("int (*app::map<int>(int))()", "int (*app::map<int>(int))", "()"),
        ("app::Foo::bar() const &&", "app::Foo::bar", "() const &&"),
        ("void app::Foo::operator+<int>(int)", "void app::Foo::operator+<int>", "(int)"),
    ],
)
def test_a_text_splits_into_name_and_signature(text: str, name: str, signature: str) -> None:
    assert split_signature(text) == (name, signature)


def test_the_constructors_of_one_address_are_one_function() -> None:
    merged = merge_aliases([record(C2), record(C1)])
    assert [(f.name, text) for f, text in merged] == [(C1, "app::widget::widget(unsigned long)")]
    both = merge_aliases([record(D1), record(D2)])
    assert [f.name for f, _ in both] == [D1]


@pytest.mark.parametrize(
    "other",
    [
        record(C2, hits=2),
        record(C2, end=89),
        record(C2, start=88),
        record(D2),
        record("_ZN3app6widgetC2Ev"),
    ],
    ids=["hits", "end", "start", "another class of name", "another text"],
)
def test_two_functions_that_differ_in_more_than_the_variant_stay_two(other: FunctionRecord) -> None:
    assert len(merge_aliases([record(C1), other])) == 2


def test_the_deleting_destructor_is_never_an_alias() -> None:
    assert not is_alias(D0, D1)
    assert not is_alias(D0, D2)
    assert len(merge_aliases([record(D0, 89, 92, 0), record(D2, 89, 92, 0)])) == 2


def test_a_name_that_differs_at_a_digit_not_after_c_or_d_is_no_alias() -> None:
    assert not is_alias("_ZN3app1f1Ev", "_ZN3app1f2Ev")
    assert not is_alias(C1, "_ZN3app6widgetC3Em")
    assert is_alias(C1, C2)


@pytest.mark.parametrize("hits", [0, 4], ids=["never ran", "ran as often"])
def test_two_bodies_with_equal_counts_read_as_one_a_known_misread(hits: int) -> None:
    assert len(merge_aliases([record(C1, hits=hits), record(C2, hits=hits)])) == 1


def test_inheriting_constructors_stay_two_a_known_miss() -> None:
    assert not is_alias(CI1, CI2)
    assert len(merge_aliases([record(CI1), record(CI2)])) == 2


def test_two_c_functions_that_differ_at_a_one_and_a_two_stay_two() -> None:
    pair = [record("fooC1"), record("fooC2")]
    assert len(merge_aliases(pair)) == 2
    report = parse_lcov(lcov(*pair))
    document = json.loads(render_gcovr_json(report, root=Path("/work")))
    assert [f["name"] for f in document["files"][0]["functions"]] == ["fooC1", "fooC2"]
    xml = render_cobertura(report, root=Path("/work"), timestamp=0)
    assert [m.get("name") for m in ElementTree.fromstring(xml).iter("method")] == ["fooC1", "fooC2"]


def test_the_gcovr_json_names_a_function_raw_and_demangled_and_reads_an_alias_once() -> None:
    report = parse_lcov(
        lcov(record(C1), record(C2), record(D0, 89, 92, 0), record("c_twice", 131, 134))
    )
    document = json.loads(render_gcovr_json(report, root=Path("/work")))
    functions = document["files"][0]["functions"]
    assert [(f["name"], f["demangled_name"], f["execution_count"]) for f in functions] == [
        (C1, "app::widget::widget(unsigned long)", 1),
        (D0, "app::widget::~widget()", 0),
        ("c_twice", "c_twice", 1),
    ]


def test_a_line_keeps_the_raw_name_of_its_function() -> None:
    report = parse_lcov(lcov(record(C1), record(C2)))
    document = json.loads(render_gcovr_json(report, root=Path("/work")))
    assert document["files"][0]["lines"][0]["function_name"] == C1


def test_cobertura_splits_the_name_and_the_signature_and_reads_an_alias_once() -> None:
    report = parse_lcov(
        lcov(
            record(C1),
            record(C2),
            record("_ZNK3app6widgetcvmEv", 98, 101),
            record("main", 148, 150),
        )
    )
    xml = ElementTree.fromstring(render_cobertura(report, root=Path("/work"), timestamp=0))
    methods = [(m.get("name"), m.get("signature")) for m in xml.iter("method")]
    assert methods == [
        ("app::widget::widget", "(unsigned long)"),
        ("app::widget::operator unsigned long", "() const"),
        ("main", ""),
    ]


def test_the_lcov_file_keeps_both_records_of_an_alias() -> None:
    assert parse_lcov(lcov(record(C1), record(C2))).totals().functions.found == 2


def test_a_file_of_thousands_of_distinct_functions_renders(
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    asked: list[tuple[str, str]] = []

    def counting(first: str, second: str) -> bool:
        asked.append((first, second))
        return is_alias(first, second)

    monkeypatch.setattr(_names, "is_alias", counting)
    mangled = [f"_Z{len(f'fn{i}')}fn{i}v" for i in range(3000)]
    functions = [record(name, start=i + 1, end=i + 1) for i, name in enumerate(mangled)]
    report = parse_lcov(lcov(*functions))
    assert len(merge_aliases(report.files[0].functions)) == 3000
    assert asked == []
    document = json.loads(render_gcovr_json(report, root=Path("/work")))
    assert len(document["files"][0]["functions"]) == 3000
    xml = ElementTree.fromstring(render_cobertura(report, root=Path("/work"), timestamp=0))
    assert len(list(xml.iter("method"))) == 3000
    assert asked == []


def test_a_run_over_the_cxx_firmware_writes_mangled_lcov_and_demangled_reports(
    tmp_path: Path,
) -> None:
    m = popcorn.Machine(
        popcorn.load_description(ROOT / "tests" / "data" / "core" / "m33.json"),
        image=popcorn.Image.elf(ELF),
    )
    m.reset()
    m.coverage.enable()
    asyncio.run(m.run(budget=100_000))
    path = tmp_path / "cov.info"
    m.coverage.collect().export_lcov(path)
    text = path.read_text()
    assert f"FN:87,88,{C1}" in text
    assert f"FN:87,88,{C2}" in text
    report = parse_lcov(text)
    document = json.loads(render_gcovr_json(report, root=ROOT))
    functions = {f["name"]: f for file in document["files"] for f in file["functions"]}
    assert (
        functions["_ZN3app7counter4bumpEm"]["demangled_name"] == "app::counter::bump(unsigned long)"
    )
    assert C2 not in functions
    assert functions[C1]["execution_count"] == 1
    assert functions["c_twice"]["demangled_name"] == "c_twice"
