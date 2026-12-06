"""FDCAN1 owns its interrupt lines 39 and 40 on every STM32U5 line, TIM17 alone owns 71.

ST's STM32U5 SVDs list FDCAN1_IT0 and FDCAN1_IT1 under FDCAN1_RAM, the message RAM window, and the
STM32U575 and STM32U585 SVDs list the TIM17 interrupt under FDCAN1 as well.

The SVDs and CMSIS headers of STM32U5F7 and STM32U5F9 carry FDCAN1 while RM0456 Table 4 note 3
says the line has none. The all-STM32U5 match of `stm32u5_fdcan1_irqs.toml` must be split to
exclude those two SVDs when a patch drops FDCAN1 from them.
"""

import pytest
from popcorn.stm32.description._builder import build_description_with_report
from popcorn.stm32.description._sources import find_sources

from .test_description_u5_lines import COUNTS

pytestmark = pytest.mark.timeout(120)


@pytest.mark.parametrize("part", COUNTS)
def test_fdcan1_owns_lines_39_and_40_and_tim17_alone_line_71(part: str) -> None:
    description = build_description_with_report(find_sources(part))[0]
    irqs = {p.name: [(line.number, line.name) for line in p.irqs] for p in description.peripherals}
    assert irqs["FDCAN1"] == [(39, "IT0"), (40, "IT1")]
    assert irqs["FDCAN1_RAM"] == []
    assert irqs["SEC_FDCAN1"] == []
    assert irqs["SEC_FDCAN1_RAM"] == []
    assert irqs["TIM17"] == [(71, "IRQ")]
    holders = [name for name, lines in irqs.items() if any(n == 71 for n, _ in lines)]
    assert holders == ["TIM17"]
    names = {irq.number: irq.name for irq in description.irqs}
    assert (names[39], names[40], names[71]) == ("FDCAN1_IT0_IRQn", "FDCAN1_IT1_IRQn", "TIM17_IRQn")
    assert len(description.irqs) == COUNTS[part][6]
