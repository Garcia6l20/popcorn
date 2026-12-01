from pathlib import Path

from popcorn_build.stm32_firmware import add_ll_firmware

here = Path(__file__).resolve().parent

entries = ["idle", "polled", "interrupt", "suspend_resume", "abort_run", "launched"]

add_ll_firmware("dma2d_ll", [here / "dma2d_ll.c"], [], entries)
