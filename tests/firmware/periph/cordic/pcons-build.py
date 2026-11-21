from pathlib import Path

from popcorn_build.stm32_firmware import STM32H573, add_ll_firmware

here = Path(__file__).resolve().parent

entries = ["idle", "zero_overhead", "polled", "interrupt", "dma"]

add_ll_firmware("cordic_ll", [here / "cordic_ll.c"], [], entries)
add_ll_firmware("cordic_ll", [here / "cordic_ll.c"], [], entries, chipset=STM32H573)
