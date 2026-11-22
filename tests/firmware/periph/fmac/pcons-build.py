from pathlib import Path

from popcorn_build.stm32_firmware import STM32H573, add_ll_firmware

here = Path(__file__).resolve().parent

entries = ["idle", "fir_polled", "fir_interrupt", "fir_dma", "iir_polled"]

add_ll_firmware("fmac_ll", [here / "fmac_ll.c"], [], entries)
add_ll_firmware("fmac_ll", [here / "fmac_ll.c"], [], entries, chipset=STM32H573)
