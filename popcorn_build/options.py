import sys

from pcons import get_var


def switch(name: str, what: str) -> bool:
    """The build variable @p name as a switch. Unset, it is OFF in a package build and ON otherwise.

    A package build is a wheel build, which sets `PCONS_BUILD_WHEEL`. OFF is announced on stderr.
    """

    on = get_var(name, not get_var("PCONS_BUILD_WHEEL", False))
    if not on:
        print(f"popcorn: {name}=OFF, {what} not built, pass {name}=ON for them", file=sys.stderr)
    return on


build_tests = switch("POPCORN_BUILD_TESTS", "tests and test firmware")
build_examples = switch("POPCORN_BUILD_EXAMPLES", "examples")
