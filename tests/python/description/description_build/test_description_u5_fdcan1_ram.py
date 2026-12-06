"""FDCAN1_RAM is a 1 KB window with no registers on every STM32U5 line, FDCAN1 keeps the 37.

ST's STM32U5 SVDs make FDCAN1_RAM the base of the FDCAN register block, but the FDCAN registers sit
at 0x4000A400 and the window at 0x4000AC00 is message RAM. The STM32U5F7VJTx instance keeps the
group name FDCAN as its IP because the CubeMX database of that part has no FDCAN IP.

The SVDs and CMSIS headers of STM32U5F7 and STM32U5F9 carry FDCAN1 while RM0456 Table 4 note 3 says
the line has none. Both STM32U5 FDCAN patch files must be split to exclude those two SVDs when a
patch drops FDCAN1 from them.
"""

from dataclasses import replace

import pytest
from popcorn.stm32.description._builder import build_description_with_report
from popcorn.stm32.description._sources import find_sources

from .test_description_u5_lines import COUNTS

pytestmark = pytest.mark.timeout(120)

PATCH = "stm32u5_fdcan1_ram_window.toml"
RAM_IP = {part: "FDCAN" if part == "STM32U5F7VJTx" else "FDCAN1_RAM" for part in COUNTS}


@pytest.mark.parametrize("part", COUNTS)
def test_the_window_and_its_alias_have_no_registers_and_fdcan1_keeps_its_37(part: str) -> None:
    sources = find_sources(part)
    after = build_description_with_report(sources)[0]
    peripherals = {p.name: p for p in after.peripherals}

    window = peripherals["FDCAN1_RAM"]
    assert window.registers == []
    assert (window.base, window.size, list(window.irqs)) == (0x4000AC00, 0x400, [])
    assert window.ip == RAM_IP[part]

    alias = peripherals["SEC_FDCAN1_RAM"]
    assert alias.registers == []
    assert (alias.base, alias.size, alias.alias_of) == (0x5000AC00, 0x400, "FDCAN1_RAM")
    assert alias.ip == window.ip

    for name, base in (("FDCAN1", 0x4000A400), ("SEC_FDCAN1", 0x5000A400)):
        fdcan = peripherals[name]
        assert (fdcan.base, fdcan.size, len(fdcan.registers)) == (base, 0x400, 37)
        assert [r.name for r in fdcan.registers][-1] == "CKDIV"

    bare = replace(sources, patches=[p for p in sources.patches if p.name != PATCH])
    assert len(sources.patches) == len(bare.patches) + 1
    before = build_description_with_report(bare)[0]
    assert [p.name for p in after.peripherals] == [p.name for p in before.peripherals]
    lost = {
        p.name: len(p.registers) - len(q.registers)
        for p, q in zip(before.peripherals, after.peripherals, strict=True)
        if len(p.registers) != len(q.registers)
    }
    assert lost == {"FDCAN1_RAM": 37, "SEC_FDCAN1_RAM": 37}
