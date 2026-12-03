from pathlib import Path

from popcorn_build.stm32_firmware import STM32H573, add_ll_firmware

here = Path(__file__).resolve().parent

entries = [
    "idle",
    "single",
    "dual",
    "nmi",
    "sram3_first",
    "sram3_last",
    "storage",
    "erase_write",
    "erase_read_write",
]

add_ll_firmware("ramcfg_ll", [here / "ramcfg_ll.c"], [], entries)
add_ll_firmware("ramcfg_ll", [here / "ramcfg_ll.c"], [], entries, chipset=STM32H573)
