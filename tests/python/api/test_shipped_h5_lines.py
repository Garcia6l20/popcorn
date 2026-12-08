"""Every shipped STM32H5 part is in a line whose errata sheet the RCC model was written from."""

from popcorn.stm32 import shipped_parts

ERRATA_LINES = ("STM32H562", "STM32H563", "STM32H573")


def test_every_shipped_h5_part_is_in_a_line_with_the_pll1_sysclk_erratum() -> None:
    unknown = [
        part
        for part in shipped_parts()
        if part.startswith("STM32H5") and not part.startswith(ERRATA_LINES)
    ]
    assert not unknown, (
        f"{unknown} are new H5 lines: read their errata sheet for the PLL1P output that feeds "
        "SYSCLK, and split the RCC rows with a line and a variant for sysclk_enable_guarded"
    )
