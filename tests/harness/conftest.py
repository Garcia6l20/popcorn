"""The sources the description build memo cases build, shared with the description tests."""

import description_sources
import pytest


def pytest_configure(config: pytest.Config) -> None:
    del config
    description_sources.configure_cmsis()


require_pin_data = description_sources.require_pin_data
u575_sources = description_sources.u575_sources
h573_sources = description_sources.h573_sources
