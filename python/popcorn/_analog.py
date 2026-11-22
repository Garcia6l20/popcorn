from __future__ import annotations

from typing import TYPE_CHECKING

from popcorn._thermal import checked_die_c

if TYPE_CHECKING:
    from popcorn._views import ViewAccess


class Analog:
    """The analog quantities of the machine that no peripheral owns, `m.analog`.

    While the machine is busy, every access raises MachineRunning outside its callbacks. A
    callback or a parked call is allowed, `loop.post(setter, at=)` sets a value at an exact time.
    """

    __slots__ = ("_access",)

    def __init__(self, access: ViewAccess) -> None:
        """View the source. Use `m.analog` instead."""
        self._access = access

    @property
    def temperature(self) -> float:
        """Die temperature in degrees Celsius, 30.0 at power-on unless `thermal=` says otherwise.
        An MCU reset keeps it, `power_cycle` returns it to the `thermal=` value, and snapshots
        carry it.

        Raises:
            ModelError: On any access, when the machine has no analog source.
        """
        return self._access.handle.die_temperature()

    @temperature.setter
    def temperature(self, celsius: float) -> None:
        """Set the die temperature.

        Raises:
            TypeError: `celsius` is a bool or not a number.
            ValueError: `celsius` is not above -273.15 and at most 200. Nothing changes then.
            ModelError: The machine has no analog source.
            MachineRunning: The machine is running, outside its callbacks.
        """
        self._access.handle.set_die_temperature(checked_die_c("temperature", celsius))
