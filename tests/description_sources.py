"""The description sources, the pin data and the CMSIS directories the description tests and the
harness cases of the description build memo share. `tests/python/description/conftest.py` and
`tests/harness/conftest.py` import the fixtures from here."""

import os
import shutil
from pathlib import Path

import pytest
from popcorn.stm32.description._errors import DescriptionError
from popcorn.stm32.description._sources import Sources, find_sources

from popcorn_build.cmsis_dirs import (
    VARIABLE,
    cmsis_device_dirs,
    missing_cmsis_packs,
    with_checkout_dirs,
)

PIN_DATA_VARIABLE = "POPCORN_STM32_PIN_DATA"


def cmsis_usage_error(missing: list[str], compiler: str | None) -> pytest.UsageError | None:
    """The error for the CMSIS device packages @p missing from the build directory when the
    cross compiler @p compiler is found, so the configure would have fetched them. None
    without a compiler, where the cases needing a header skip."""
    if not missing or compiler is None:
        return None
    return pytest.UsageError(f"run the configure, build/deps lacks {', '.join(missing)}")


def configure_cmsis() -> None:
    """Puts the checkout's fetched CMSIS device `Include` directories first in
    `POPCORN_CMSIS_DEVICE_DIRS`, keeping the entries already set. Raises pytest.UsageError
    when `arm-none-eabi-gcc` is on PATH and the build directory lacks a listed package."""
    error = cmsis_usage_error(missing_cmsis_packs(), shutil.which("arm-none-eabi-gcc"))
    if error is not None:
        raise error
    dirs = cmsis_device_dirs()
    if dirs:
        os.environ[VARIABLE] = with_checkout_dirs(os.environ.get(VARIABLE), dirs)


def require_pin_data() -> Path:
    """The STM32_open_pin_data checkout named by POPCORN_STM32_PIN_DATA, skips when unset."""
    value = os.environ.get(PIN_DATA_VARIABLE)
    if not value:
        pytest.skip(f"set {PIN_DATA_VARIABLE} to a STM32_open_pin_data checkout")
    return Path(value)


@pytest.fixture(scope="session")
def u575_sources() -> Sources:
    """Sources of STM32U575QGIx found on this machine, skips naming what find_sources
    searched."""
    try:
        return find_sources("STM32U575QGIx")
    except DescriptionError as exc:
        pytest.skip(f"STM32U575QGIx sources not found: {exc}")


@pytest.fixture(scope="session")
def h573_sources() -> Sources:
    """Sources of STM32H573AIIx found on this machine, skips naming what find_sources searched
    and when the CMSIS header stm32h573xx.h is not among them."""
    try:
        sources = find_sources("STM32H573AIIx")
    except DescriptionError as exc:
        pytest.skip(f"STM32H573AIIx sources not found: {exc}")
    if sources.cmsis_header is None:
        pytest.skip("stm32h573xx.h not found by find_sources, set POPCORN_CMSIS_DEVICE_DIRS")
    return sources
