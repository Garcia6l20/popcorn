from pathlib import Path

from popcorn_build.stm32_firmware import STM32H573, add_ll_firmware

here = Path(__file__).resolve().parent

entries = ["idle", "single", "dual", "nmi"]

add_ll_firmware("ramcfg_ll", [here / "ramcfg_ll.c"], [], entries)
add_ll_firmware("ramcfg_ll", [here / "ramcfg_ll.c"], [], entries, chipset=STM32H573)
