from __future__ import annotations

import math
from dataclasses import dataclass

DIE_C_FLOOR = -273.15
DIE_C_CEILING = 200.0


def checked_die_c(name: str, value: float) -> float:
    """The die temperature in degrees Celsius as a float.

    Raises:
        TypeError: `value` is a bool or not a number.
        ValueError: `value` is not above -273.15 or above 200, or not finite.
    """
    if isinstance(value, bool) or not isinstance(
        value, (int, float)
    ):  # pyright: ignore[reportUnnecessaryIsInstance]
        raise TypeError(f"{name}: expected a number, not {type(value).__qualname__}")
    celsius = float(value)
    if not math.isfinite(celsius) or not DIE_C_FLOOR < celsius <= DIE_C_CEILING:
        raise ValueError(
            f"{name}: a die temperature above {DIE_C_FLOOR} and at most {DIE_C_CEILING} degrees "
            f"Celsius, not {value}"
        )
    return celsius


@dataclass(frozen=True, slots=True)
class ThermalOptions:
    """Thermal configuration of the board.

    Attributes:
        die_c: Die temperature in degrees Celsius the machine starts at and returns to after
            `power_cycle`, above -273.15 and at most 200. 30.0 is the reference temperature of the
            STM32H5 temperature sensor.
    """

    die_c: float = 30.0
