"""C++ names of functions in the gcovr JSON and Cobertura reports."""

from __future__ import annotations

import functools
from collections.abc import Sequence

from popcorn import _core
from popcorn.coverage.report._model import FunctionRecord

__all__ = ["demangled", "is_alias", "merge_aliases", "split_signature"]


@functools.lru_cache(maxsize=8192)
def demangled(name: str) -> str:
    """The demangled text of a mangled C++ function name, `name` itself when it is no mangled
    C++ name or the demangler refuses it."""
    if not name.startswith("_Z"):
        return name
    return _core.demangle(name) or name


def split_signature(text: str) -> tuple[str, str]:
    """The name and the signature of a demangled function text, as gcovr 8.8 splits them.

    The signature starts at the `(` that matches the last `)` of the text and runs to its end, so
    `const`, `&` and ` [clone .x]` suffixes belong to it. The return type of a template stays in
    the name. A text with no function parentheses, a variable or `(anonymous namespace)::x`, is a
    name with an empty signature.
    """
    if "(" not in text:
        return text, ""
    closed = 0
    signature = ""
    for opened, part in enumerate(reversed(text.split("(")), 1):
        signature = f"({part}{signature}"
        closed += part.count(")")
        if opened == closed:
            break
    else:
        return text, ""
    name = text[: -len(signature)]
    return (name, signature) if name else (text, "")


def is_alias(first: str, second: str) -> bool:
    """Whether two mangled names are the complete and base variants of one constructor or
    destructor: equal but for a `1` in one and a `2` in the other, right after a `C` or `D`."""
    if len(first) != len(second):
        return False
    differing = [at for at, (a, b) in enumerate(zip(first, second, strict=True)) if a != b]
    if len(differing) != 1:
        return False
    at = differing[0]
    return at > 0 and {first[at], second[at]} == {"1", "2"} and first[at - 1] in "CD"


def merge_aliases(functions: Sequence[FunctionRecord]) -> list[tuple[FunctionRecord, str]]:
    """Each function with its demangled text, the aliases of one address read once.

    The `FN` records of an lcov file carry no address. Two C++ functions with one demangled text,
    one start line, one end line and one hit count, whose names `is_alias` joins, are taken for
    the `C1` and `C2` of one constructor, or the `D1` and `D2` of one destructor, and read as one
    function named by the smaller of the two. This is inferred, not measured on silicon: two real
    bodies that ran as often, or not at all, read as one too, and aliases of any other kind, such
    as the `CI1` and `CI2` of an inheriting constructor, stay two. `D0` is never an alias. A name
    that is no mangled C++ name has no demangled text and is kept as it is.
    """
    merged: list[tuple[FunctionRecord, str]] = []
    positions: dict[tuple[str, int, int | None, int], list[int]] = {}
    for function in functions:
        text = demangled(function.name)
        if text != function.name:
            key = (text, function.start, function.end, function.hits)
            held = next(
                (
                    at
                    for at in positions.get(key, ())
                    if is_alias(merged[at][0].name, function.name)
                ),
                None,
            )
            if held is not None:
                if function.name < merged[held][0].name:
                    merged[held] = (function, text)
                continue
            positions.setdefault(key, []).append(len(merged))
        merged.append((function, text))
    return merged
