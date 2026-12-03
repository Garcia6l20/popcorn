"""Views of the machine state: memory, core registers, peripheral registers."""

from __future__ import annotations

import enum
import math
import numbers
import struct
from collections.abc import Callable, Iterable, Iterator, Sequence
from typing import TYPE_CHECKING, Any, Literal, cast, override

from popcorn import _core
from popcorn._enums import PinMode
from popcorn._errors import ConfigError
from popcorn._limits import MAX_PS
from popcorn._rng import MAX_QUEUED, checked_int
from popcorn._thermal import checked_die_c
from popcorn.units import VirtualTime

type AnalogBank = Literal["A", "B"]
"""Channel bank of an ADC input: "B" names the STM32L1 Cat.3 to Cat.6 bank B channels on a pad
of their own, `ADC_IN12b` for channel 12."""

_BANKS: dict[str, _core.AdcBank] = {"A": _core.AdcBank.a, "B": _core.AdcBank.b}


def native_bank(bank: AnalogBank) -> _core.AdcBank:
    """`bank` as the native binding takes it."""
    return _BANKS[bank]


def _channel_list(mask: int, suffix: str, separator: str) -> str:
    return separator.join(f"{n}{suffix}" for n in range(32) if mask >> n & 1) or "none"


if TYPE_CHECKING:
    from popcorn._audio import AudioStream
    from popcorn._part_description import PartDescription
    from popcorn._pdm import FilterTap, PdmMic
    from popcorn._refs import Pending
    from popcorn._streams import UartStream
    from popcorn._usb import UsbHost

type Poster = Callable[[_core.AccessOp], Pending[tuple[Any, VirtualTime]]]
"""Posts one native command to the machine, `Machine._post`: its value and its time."""

MAX_PIN_EDGES = 65536
"""Most edges one `Pin.drive_edges` call takes, and most edges a GPIO port keeps pending."""


class ViewAccess:
    """What a view needs from its machine: the native handle, which refuses an access while the
    machine is busy outside its callbacks, its UART and audio streams, its USB hosts and its PDM
    microphones and filter outputs."""

    __slots__ = ("audio", "handle", "mic", "output", "ports", "post", "usb")

    def __init__(
        self,
        handle: _core.MachineHandle,
        ports: Callable[[str], UartStream] | None = None,
        audio: Callable[[str, str], AudioStream] | None = None,
        usb: Callable[[str], UsbHost] | None = None,
        post: Poster | None = None,
        mic: Callable[[str, int, str], PdmMic] | None = None,
        output: Callable[[str, int], FilterTap] | None = None,
    ) -> None:
        self.handle = handle
        self.ports = ports
        self.audio = audio
        self.usb = usb
        self.post = post
        self.mic = mic
        self.output = output


class ScalarView[T: (int, float)]:
    """Little-endian scalars of one type, indexed by guest address: `m.mem.u32[addr] = 5`."""

    __slots__ = ("_access", "_format", "_size", "_space")

    def __init__(
        self,
        access: ViewAccess,
        fmt: str,
        space: _core.MemorySpace = _core.MemorySpace.debugger,
    ) -> None:
        self._access = access
        self._format = "<" + fmt
        self._size = struct.calcsize(self._format)
        self._space = space

    def __getitem__(self, address: int) -> T:
        value: T = struct.unpack(
            self._format, self._access.handle.read_memory(address, self._size, self._space)
        )[0]
        return value

    def __setitem__(self, address: int, value: T) -> None:
        try:
            data = struct.pack(self._format, value)
        except (struct.error, OverflowError) as error:
            raise ValueError(f"{value!r} does not fit {self._format[1:]}: {error}") from error
        self._access.handle.write_memory(address, data, self._space)


def space_of[T: (int, float)](view: ScalarView[T] | Memory) -> _core.MemorySpace:
    """The view an accessor reads through: the unfiltered debugger view or a filtered one."""
    return view._space  # pyright: ignore[reportPrivateUsage]


class Memory:
    """Guest memory as the debugger sees it: flash writable, MMIO through the models.

    `secure` and `nonsecure` are the same memory seen through the core's security
    attribution and the bus firewall, as a privileged debug access of that state. A bus error
    raises BusAccessError, an EmulationError, naming the failing address and whether the bus
    denied the access or nothing is mapped there.
    """

    __slots__ = (
        "_access",
        "_filtered",
        "_space",
        "f32",
        "f64",
        "i8",
        "i16",
        "i32",
        "i64",
        "u8",
        "u16",
        "u32",
        "u64",
    )

    def __init__(
        self,
        access: ViewAccess,
        space: _core.MemorySpace = _core.MemorySpace.debugger,
    ) -> None:
        self._access = access
        self._space = space
        self._filtered: tuple[Memory, Memory] | None = None
        self.u8 = ScalarView[int](access, "B", space)
        self.u16 = ScalarView[int](access, "H", space)
        self.u32 = ScalarView[int](access, "I", space)
        self.u64 = ScalarView[int](access, "Q", space)
        self.i8 = ScalarView[int](access, "b", space)
        self.i16 = ScalarView[int](access, "h", space)
        self.i32 = ScalarView[int](access, "i", space)
        self.i64 = ScalarView[int](access, "q", space)
        self.f32 = ScalarView[float](access, "f", space)
        self.f64 = ScalarView[float](access, "d", space)

    def _views(self) -> tuple[Memory, Memory]:
        if self._space != _core.MemorySpace.debugger:
            raise AttributeError("a filtered memory view has no secure or nonsecure view")
        if self._filtered is None:
            self._filtered = (
                Memory(self._access, _core.MemorySpace.secure),
                Memory(self._access, _core.MemorySpace.nonsecure),
            )
        return self._filtered

    @property
    def secure(self) -> Memory:
        """Memory as a privileged Secure debug access sees it, DDI0553B.z B13.3.4.

        Each access is attributed by the SAU and the IDAU first: at a Non-secure address it
        goes out as a Non-secure access. The bus firewall then decides it as a CPU access with
        those attributes, the GTZC TZSC, MPCBB and MPCWM, the FLASH SECBB, PRIVBB and HDP, and
        the TrustZone-aware peripherals: a refused read reads 0, a refused write is dropped. A
        write to flash follows the rule of a read there. No illegal access event is raised,
        the TZIC flags and GTZC_IRQn stay as they are. Unmodelled data raises ModelError as
        through `m.mem`. On a machine without TrustZone enabled each access is a DAP access of
        the Secure state, decided by the bus firewall: the STM32H5 FLASH HDP areas and the
        STM32L1 PCROP sectors read 0 through it. The STM32L4 FLASH adds two rules, RM0351 3.5.
        At RDP level 1 an access to the flash raises BusAccessError, and so does one to the OTP
        area or SRAM2, inferred. At level 2 every access does. A PCROP area reads 0, inferred,
        and sets FLASH_SR.RDERR, and a write to it is dropped. With no firewall it reads and
        writes as `m.mem`.
        """
        return self._views()[0]

    @property
    def nonsecure(self) -> Memory:
        """Memory as a privileged Non-secure debug access sees it, DDI0553B.z B13.3.4.

        An access to an address the SAU or the IDAU makes Secure or Non-secure callable raises
        BusAccessError with `denied` True, "bus error at <address>: denied", the debug access
        error of RWMRR.
        Every other access goes through the bus firewall as `secure` describes, so Secure
        data never reads through this view. On a machine without TrustZone enabled it acts as
        `secure` does there.
        """
        return self._views()[1]

    def read(self, address: int, size: int) -> bytes:
        """`size` bytes from `address`."""
        return self._access.handle.read_memory(address, size, self._space)

    def write(self, address: int, data: bytes) -> None:
        """Write `data` at `address`.

        Through `secure` or `nonsecure` the bytes go out one access at a time, as a debug
        access port does: when an access raises BusAccessError, the bytes before it are
        written and the rest are not.
        """
        self._access.handle.write_memory(address, data, self._space)

    def write_masked(self, address: int, mask: bytes, data: bytes) -> None:
        """Write the bits of `data` that `mask` selects at `address`, in one access."""
        self._access.handle.write_memory_masked(address, mask, data, self._space)

    def cstring(self, address: int, limit: int = 256) -> str:
        """The NUL-terminated string at `address`, at most `limit` bytes, UTF-8 with
        replacement characters.

        Reads up to the end of each 64-byte block at once, byte by byte where a block read
        meets a bus error, so a string ending just before unmapped memory still reads.
        """
        return self._access.handle.cstring(address, limit, self._space).decode(
            "utf-8", errors="replace"
        )


class RegisterBank[R: enum.Enum]:
    """Core registers by typed enum, `bank[Reg.PSP]`. The generated `Registers` adds one typed
    attribute per register."""

    __slots__ = ("_access", "_index")

    def __init__(self, access: ViewAccess, names: Sequence[str]) -> None:
        self._access = access
        self._index = {name: index for index, name in enumerate(names)}

    def _slot(self, register: R) -> int:
        name = str(register.value)
        index = self._index.get(name)
        if index is None:
            raise ConfigError(
                f"this core has no register {name}",
                file="registers",
                key=name,
                expected="a register of this core",
            )
        return index

    def __getitem__(self, register: R) -> int:
        return self._access.handle.read_register(self._slot(register))

    def __setitem__(self, register: R, value: int) -> None:
        if value < 0 or value >> 64:
            raise ValueError(f"{value} does not fit a register")
        self._access.handle.write_register(self._slot(register), value)

    def names(self) -> tuple[str, ...]:
        """Register names of this core, in the arch module's order."""
        return tuple(self._index)


class FieldBits:
    """Position of a register field."""

    __slots__ = ("lsb", "mask", "width")

    def __init__(self, lsb: int, width: int) -> None:
        self.lsb = lsb
        self.width = width
        self.mask = ((1 << width) - 1) << lsb


class RegisterView:
    """One peripheral register: `.value` for the whole word, a field by name as a bit slice.

    Writes go over the bus as the debugger, as `m.mem` and `write()` do, so the model and the
    description's write effects act: `.value = v` writes the word, `.FIELD = v` writes the word
    with the field's bits and every sibling field at the value its write effect ignores. Reads
    are storage peeks, so `.value` and a field getter never fire a read effect such as
    clear-on-read: `read()` is the bus read. `poke()` stores without any effect. On a
    peripheral without a model, `read()` and every write raise ModelError, as `m.mem` does,
    while `.value`, the field getters and `poke()` still reach the storage. Every access
    raises MachineRunning while the machine is busy, outside its callbacks: `m.ref` refs reach
    the register then.
    """

    __slots__ = ("_access", "_base", "_fields", "_name", "_offset", "_peripheral", "_width")

    _access: ViewAccess
    _base: int
    _fields: dict[str, FieldBits]
    _name: str
    _offset: int
    _peripheral: str
    _width: int

    def __init__(
        self, access: ViewAccess, peripheral: str, base: int, register: _core.RegisterDesc
    ) -> None:
        object.__setattr__(self, "_access", access)
        object.__setattr__(self, "_base", base)
        object.__setattr__(self, "_peripheral", peripheral)
        object.__setattr__(self, "_name", register.name)
        object.__setattr__(self, "_offset", register.offset)
        object.__setattr__(self, "_width", register.width)
        object.__setattr__(
            self, "_fields", {f.name: FieldBits(f.lsb, f.width) for f in register.fields}
        )

    @property
    def name(self) -> str:
        """Register name."""
        return self._name

    @property
    def offset(self) -> int:
        """Offset in the peripheral."""
        return self._offset

    @property
    def fields(self) -> tuple[str, ...]:
        """Field names."""
        return tuple(self._fields)

    def read(self) -> int:
        """Read the register over the bus as the debugger, so a model reacts."""
        return self._bus().__getitem__(self._base + self._offset)

    def write(self, value: int) -> None:
        """Write the register over the bus as the debugger, so a model reacts.

        Args:
            value: The value to write.
        """
        self._bus()[self._base + self._offset] = value

    def _bus(self) -> ScalarView[int]:
        memory = Memory(self._access)
        return {8: memory.u8, 16: memory.u16, 32: memory.u32}[self._width]

    @property
    def value(self) -> int:
        """Stored value of the whole register, the word as the models last updated it.

        A register a model computes lazily, such as TIM CNT or the RTC calendar TR, DR and SSR,
        shows its value at the model's last access or event, on a stopped machine as during a
        run.
        """
        return self._access.handle.peek(self._peripheral, self._offset, self._width)

    @value.setter
    def value(self, value: int) -> None:
        """Write the whole register over the bus as the debugger, as `write()` does.

        Raises:
            ValueError: `value` does not fit the register.
        """
        if value < 0 or value >> self._width:
            raise ValueError(f"{value} does not fit the {self._width}-bit register {self._name}")
        self.write(value)

    def poke(self, value: int | None = None, /, **fields: int) -> None:
        """Store the register, or some of its fields, without the model or any write effect.

        `poke(v)` stores the whole word, `poke(F=v, G=w)` stores the named fields in one store
        and keeps the other bits.

        Raises:
            TypeError: Both a value and fields, or neither, are given.
            AttributeError: A field name is not a field of the register.
            ValueError: A value does not fit the register or its field.
        """
        if (value is None) == (not fields):
            raise TypeError("poke() takes exactly one of a register value or field keywords")
        if value is not None:
            if value < 0 or value >> self._width:
                raise ValueError(
                    f"{value} does not fit the {self._width}-bit register {self._name}"
                )
            self._access.handle.poke(self._peripheral, self._offset, self._width, value)
            return
        mask = 0
        bits = 0
        for name, field_value in fields.items():
            field = self._field(name)
            if field_value < 0 or field_value >> field.width:
                raise ValueError(f"{field_value} does not fit the {field.width}-bit field {name}")
            mask |= field.mask
            bits |= field_value << field.lsb
        self._access.handle.poke_masked(self._peripheral, self._offset, self._width, mask, bits)

    def _field(self, name: str) -> FieldBits:
        field = self._fields.get(name)
        if field is None:
            raise AttributeError(
                f"{self._peripheral}.{self._name} has no field {name},"
                f" fields: {', '.join(self._fields)}"
            )
        return field

    def __getattr__(self, name: str) -> int:
        field = self._field(name)
        return (self.value & field.mask) >> field.lsb

    @override
    def __setattr__(self, name: str, value: int) -> None:
        if name == "value":
            object.__setattr__(self, name, value)
            return
        field = self._field(name)
        if value < 0 or value >> field.width:
            raise ValueError(f"{value} does not fit the {field.width}-bit field {name}")
        self._access.handle.write_field(
            self._peripheral, self._offset, self._width, field.mask, value << field.lsb
        )

    @override
    def __repr__(self) -> str:
        return f"<{self._peripheral}.{self._name} @ {self._offset:#x}>"


class PeripheralView:
    """One peripheral: its registers by name, or by alias, such as the SVD name `TIM1_CR1` the
    register `CR1` of TIM1 answers to."""

    __slots__ = ("_access", "_base", "_name", "_names", "_registers")

    def __init__(self, access: ViewAccess, peripheral: _core.PeripheralDesc) -> None:
        self._access = access
        self._name = peripheral.name
        self._base = peripheral.base
        self._names = tuple(r.name for r in peripheral.registers)
        aliases = {alias: r for r in peripheral.registers for alias in r.aliases or ()}
        self._registers = aliases | {r.name: r for r in peripheral.registers}

    @property
    def registers(self) -> tuple[str, ...]:
        """Register names. Aliases, such as the SVD name `TIM1_CR1` of `CR1`, are left out,
        and look the register up as its name does."""
        return self._names

    @property
    def held_in_reset(self) -> bool:
        """Whether a bus reset bit holds this peripheral in reset, such as its STM32 RCC reset
        bit at 1. While held, the machine ignores every bus write to the peripheral."""
        return self._access.handle.held_in_reset(self._name)

    @property
    def clock_gated(self) -> bool:
        """Whether this peripheral's bus clock is gated, such as its STM32 RCC enable bit at 0.
        While gated, firmware and DMA reads of the peripheral give 0 and their writes are lost."""
        return self._access.handle.clock_gated(self._name)

    @property
    def port(self) -> UartStream:
        """The host end of this UART, connected on first use, replacing its board endpoint.

        Raises:
            ModelError: The peripheral's model is not a UART.
            ConfigError: A `UartDevice` is this UART's far end.
        """
        if self._access.ports is None:
            raise AttributeError(f"{self._name} has no port in this machine")
        return self._access.ports(self._name)

    def audio(self, block: Literal["A", "B"]) -> AudioStream:
        """The far end of audio block `block` of this SAI, connected at machine build.

        Raises:
            AttributeError: The machine has no audio streams.
            ModelError: The peripheral's model is not the built-in SAI.
            ConfigError: `block` is neither "A" nor "B".
        """
        if self._access.audio is None:
            raise AttributeError(f"{self._name} has no audio blocks in this machine")
        return self._access.audio(self._name, block)

    def mic(self, sitf: int, edge: Literal["rising", "falling"]) -> PdmMic:
        """The sensor on clock edge `edge` of serial interface `sitf` of this MDF or ADF,
        connected at machine build.

        Raises:
            AttributeError: The machine has no PDM microphones.
            ModelError: The peripheral's model is not the built-in MDF or ADF.
            ConfigError: `sitf` is past the last serial interface, or `edge` is neither
                "rising" nor "falling".
        """
        if self._access.mic is None:
            raise AttributeError(f"{self._name} has no microphones in this machine")
        return self._access.mic(self._name, sitf, edge)

    def output(self, filter: int) -> FilterTap:
        """The samples digital filter `filter` of this MDF or ADF writes, connected at machine
        build.

        Raises:
            AttributeError: The machine has no filter outputs.
            ModelError: The peripheral's model is not the built-in MDF or ADF.
            ConfigError: `filter` is past the last digital filter.
        """
        if self._access.output is None:
            raise AttributeError(f"{self._name} has no filter outputs in this machine")
        return self._access.output(self._name, filter)

    @property
    def host(self) -> UsbHost:
        """The virtual USB host of this device controller, built with the machine from
        `Periph(host=)` of the machine description or `Machine(usb=)`.

        Raises:
            AttributeError: The machine has no USB hosts.
            ModelError: The controller has no virtual host.
        """
        if self._access.usb is None:
            raise AttributeError(f"{self._name} has no USB host in this machine")
        return self._access.usb(self._name)

    def pin(self, number: int) -> Pin:
        """Pin `number` of this GPIO port.

        Raises:
            ConfigError: `number` is not 0 to 15.
        """
        if not 0 <= number <= 15:
            raise ConfigError(
                f"{self._name}: no pin {number}", key="pin", expected="a pin from 0 to 15"
            )
        return Pin(self._access, self._name, number)

    def input(self, channel: int, *, bank: AnalogBank = "A") -> AnalogInput:
        """External channel `channel` of bank `bank` of this ADC. The ADC model gives the
        external channels: 1 to 17 on the STM32U5 ADC1, 0 to 15, 18 and 19 on the STM32H5 ADC1
        and ADC2, 0 to 15 and 18 to 25 on the STM32L1 Cat.1 and Cat.2 ADC, with 27 to 31 from
        Cat.3. Bank "B" holds the STM32L1 Cat.3 to Cat.6 channels on a pad of their own, 0 to 3
        and 6 to 12, `input(12, bank="B")` for ADC_IN12b. Every other ADC has bank A only. A bank
        B channel sharing its pad with bank A is driven as that bank A channel.

        Raises:
            ConfigError: `bank` is not "A" or "B", `channel` is not an external channel of the
                bank, a bank B channel shares its pad with bank A, or the part's package does not
                bond its pad.
            ModelError: The peripheral's model is not the built-in ADC.
        """
        if bank not in _BANKS:
            raise ConfigError(f"{self._name}: no bank {bank!r}", key="bank", expected='"A" or "B"')
        handle = self._access.handle
        native = _BANKS[bank]
        suffix = "b" if bank == "B" else ""
        mask = handle.adc_channels(self._name, native)
        if not 0 <= channel < 32 or not mask >> channel & 1:
            if bank == "B" and mask == 0:
                raise ConfigError(
                    f"{self._name}: no bank B", key="bank", expected="bank A, the ADC has one bank"
                )
            shared = (
                bank == "B"
                and 0 <= channel < 32
                and handle.adc_channels(self._name, _BANKS["A"]) >> channel & 1
            )
            raise ConfigError(
                (
                    f"{self._name}: channel {channel}b shares the pad of bank A channel {channel}"
                    if shared
                    else f"{self._name}: no external channel {channel}{suffix}"
                ),
                key="channel",
                expected=(
                    f"an external channel, one of {_channel_list(mask, '', ', ')}"
                    if bank == "A"
                    else "a bank B channel on a pad of its own, one of "
                    + _channel_list(mask, "b", ", ")
                ),
            )
        bonded = handle.adc_bonded_channels(self._name, native)
        if not bonded >> channel & 1:
            raise ConfigError(
                f"{self._name}: channel {channel}{suffix} reaches no package pin",
                key="channel",
                expected=(
                    f"a bonded channel, one of {_channel_list(bonded, '', ' ')}"
                    if bank == "A"
                    else f"a bonded bank B channel, one of {_channel_list(bonded, 'b', ' ')}"
                ),
            )
        return AnalogInput(self._access, self._name, channel, bank)

    def raise_ecc_error(self, sram: str, address: int, *, double: bool = False) -> None:
        """Report an ECC error detected on a read of an SRAM of this RAMCFG. The call stands for
        the read: the flags and the latched address follow the interrupt enable bits and `ALE`
        of the SRAM, as in silicon, and no memory changes. While `ECCE` of the SRAM is clear nothing
        happens, as a silicon read returns the raw value. Only the built-in RAMCFG of the
        STM32U5 and STM32H5 has it.

        Args:
            sram: The SRAM, `"SRAM2"`, `"SRAM3"` or `"BKPSRAM"`.
            address: Absolute bus address of the word, latched in `SEAR` or `DEAR`.
            double: A double error when true, else a single error.

        Raises:
            TypeError: `address` is a bool or not an int.
            ValueError: `address` is outside 0 to 2**32 - 1.
            ConfigError: The part has no SRAM of that name with ECC.
            ModelError: The peripheral's model is not the built-in RAMCFG.
            MachineRunning: The machine is running, outside its callbacks.
        """
        self._access.handle.ramcfg_raise_ecc_error(
            self._name, sram, checked_int("address", address, 0xFFFF_FFFF), double
        )

    def inject_ecc_error(self, address: int, data_mask: int = 1, check_mask: int = 0) -> None:
        """Make the word at `address` hold an ECC error as the test procedure of RM0456 6.3.2 and
        RM0481 6.3.2 leaves it. Memory takes the stored word XOR `data_mask` and the check byte
        the code of the stored word XOR `check_mask`, then the word is decoded as setting `ECCE`
        decodes it: a syndrome of 0 leaves the flipped word with no error, the column of a data
        bit a single error with the corrected word in memory, any other odd syndrome a single
        error with the word raw, and an even one a double error with the word raw. One flipped
        bit is a single error, two a double error. The next CPU or DMA read reports the error
        as it reports one the procedure left. The call sets no flag. Only the built-in RAMCFG of
        the STM32U5 and STM32H5 has it.

        Args:
            address: Absolute bus address of the word, through the Non-secure or the Secure
                alias, in the ECC range of SRAM2, BKPSRAM or the first 256 KB of SRAM3.
            data_mask: Data bits to flip, 0 to 2**32 - 1.
            check_mask: Check bits to flip, 0 to 0x7F.

        Raises:
            TypeError: An argument is a bool or not an int.
            ValueError: An argument is out of its range, or `address` is not an aligned word in
                the ECC range of an SRAM of the part.
            ModelError: `ECCE` of SRAM x is clear, with `register` `"MxCR"`, the word already
                holds an error, with `register` `"MxISR"`, or the peripheral's model is not the
                built-in RAMCFG.
            MachineRunning: The machine is running, outside its callbacks.
        """
        self._access.handle.ramcfg_inject_ecc_error(
            self._name,
            checked_int("address", address, 0xFFFF_FFFF),
            checked_int("data_mask", data_mask, 0xFFFF_FFFF),
            checked_int("check_mask", check_mask, 0x7F),
        )

    @property
    def temperature(self) -> float:
        """Die temperature in degrees Celsius of the DTS, the value of `m.analog.temperature`.

        Raises:
            AttributeError: The peripheral is not the DTS.
            ModelError: The machine has no analog source.
        """
        if self._name != "DTS":
            raise AttributeError(f"{self._name} has no die temperature")
        return self._access.handle.die_temperature()

    @temperature.setter
    def temperature(self, celsius: float) -> None:
        """Set the die temperature of the machine, as `m.analog.temperature` does.

        Raises:
            AttributeError: The peripheral is not the DTS.
            TypeError: `celsius` is a bool or not a number.
            ValueError: `celsius` is not above -273.15 and at most 200.
            MachineRunning: The machine is running, outside its callbacks.
        """
        if self._name != "DTS":
            raise AttributeError(f"{self._name} has no die temperature")
        self._access.handle.set_die_temperature(checked_die_c("temperature", celsius))

    @property
    def entropy(self) -> RngEntropy:
        """The word source of this RNG: seed, generator position, queued and stuck words.
        Built without a native call: a peripheral whose model is not the built-in RNG raises
        ModelError at the first access of the view."""
        return RngEntropy(self._access, self._name)

    def __getattr__(self, name: str) -> RegisterView:
        register = self._registers.get(name)
        if register is None:
            raise AttributeError(f"{self._name} has no register {name}")
        return RegisterView(self._access, self._name, self._base, register)

    def __getitem__(self, name: str) -> RegisterView:
        return self.__getattr__(name)

    @override
    def __dir__(self) -> list[str]:
        return [*self._names]


class Pin:
    """One GPIO pin, `m.periph.GPIOB.pin(5)`, through the GPIO model.

    Setting `level` drives the pin from outside the MCU: an input reads it, an output keeps its
    own level. The drive is board state, kept across an MCU reset and restored by snapshots.
    While the machine is busy, every access raises MachineRunning outside its callbacks:
    `m.write((m.ref.periph.GPIOA.pin(0).level, True))` drives the pin at a block boundary then.
    `drive_at` and `drive_edges` drive it at exact virtual times instead, parked or running. A
    pin in alternate function mode gives its edges to the input its AF selects, such as
    `tim3_ch1` or `tim2_etr`. Every access raises ModelError when the port's model is not a
    GPIO port, and ConfigError at the call, parked or running, for a pin the part's package does
    not bond, outside the port's `bonded` mask in the description. The firmware reaches every
    pin through the registers.

    `volts` is the analog level of the pin that an ADC channel on its pad converts: the level a
    peripheral output such as a DAC drives on it, else the board's analog drive, else 0.0. Setting
    it drives the board's analog level, in whole microvolts, apart from `level`, and
    `release_volts` stops that drive. The analog drive is board state as `level` is, and the
    drive of `m.periph.ADC1.input(n).volts` is the same drive on the channel's pad.
    """

    __slots__ = ("_access", "number", "port")

    def __init__(self, access: ViewAccess, port: str, number: int) -> None:
        """View a pin. Use `m.periph.<GPIOx>.pin(n)` instead."""
        self._access = access
        self.port = port
        self.number = number

    @property
    def level(self) -> bool:
        """Level as the input data register reads it."""
        return self._access.handle.gpio_level(self.port, self.number)

    @level.setter
    def level(self, value: bool | int) -> None:
        self._access.handle.gpio_drive(self.port, self.number, bool(value))

    def release(self) -> None:
        """Stop driving the pin, leaving it to its pull.

        Raises:
            MachineRunning: The machine is busy, outside its callbacks.
        """
        self._access.handle.gpio_drive(self.port, self.number, None)

    @property
    def volts(self) -> float:
        """Analog level of the pin in volts: a peripheral output's drive, else the board's
        analog drive, else 0.0.

        Raises:
            TypeError: A set value is a bool or not a real number.
            ValueError: A set value is not a voltage from 0 to 4294.967295 V.
        """
        return self._access.handle.gpio_volts(self.port, self.number) / 1e6

    @volts.setter
    def volts(self, value: float) -> None:
        self._access.handle.gpio_drive_volts(self.port, self.number, microvolts_of(value))

    def release_volts(self) -> None:
        """Stop the board's analog drive of the pin, its analog level then 0.0 or a peripheral
        output's drive.

        Raises:
            MachineRunning: The machine is busy, outside its callbacks.
        """
        self._access.handle.gpio_drive_volts(self.port, self.number, None)

    def drive_at(self, level: bool, *, at: VirtualTime) -> Pending[VirtualTime]:
        """Drive the pin to `level` at exactly `at`, as `drive_edges([(at, level)])` does.

        Raises:
            TypeError: As `drive_edges`.
            ValueError: As `drive_edges`.
            ConfigError: As `drive_edges`.
            ModelError: As `drive_edges`.
            RuntimeError: As `drive_edges`.
        """
        return self.drive_edges([(at, level)])

    def drive_edges(self, edges: Sequence[tuple[VirtualTime, bool]]) -> Pending[VirtualTime]:
        """Drive the pin to each level at its time, posted as one command as `UartStream.write`
        is: at once while the machine is parked, at the next block boundary while it runs.

        Each edge applies at exactly its `VirtualTime`, machine time since reset, through a GPIO
        model event, whatever the block boundary the command ran at: the level reaches the
        input data register, the pin listeners, EXTI and, in alternate function mode, the input
        the AF selects. An edge at the time the command runs applies at the next event dispatch,
        before the next instruction. Edges of one time apply in list order, after the model
        events of that instant. The list is checked whole before anything is scheduled: it
        schedules every edge or none.

        Pending edges are board state, as a drive is: snapshots save them, and an MCU reset of
        any kind keeps each at its instant, so an edge due at `m.time` T before a reset at R
        applies at `m.time` T - R after it. After a reset, edges of one instant on different
        ports apply in port order. A `level` set or a `release` applies at once and leaves
        pending edges in place. Await the result for the time the command ran at.

        Raises:
            TypeError: `edges` is no sequence of `(VirtualTime, bool)` pairs.
            ValueError: `edges` holds no edge or more than 65536, is not sorted by time, or an
                edge time is outside 0 to 2**64 - 1 ps. From the await, the first edge is
                already past when the command runs.
            ConfigError: From the await, the port would keep more than 65536 pending edges.
            ModelError: The port's model is not a GPIO port.
            RuntimeError: Called from a handler, a hook or a model.
        """
        if isinstance(edges, str | bytes | bytearray) or not isinstance(
            cast(object, edges), Sequence
        ):
            raise TypeError(f"drive_edges() takes a sequence of (VirtualTime, bool), not {edges!r}")
        if not 1 <= len(edges) <= MAX_PIN_EDGES:
            raise ValueError(f"drive_edges() takes 1 to {MAX_PIN_EDGES} edges, not {len(edges)}")
        times: list[int] = []
        levels: list[int] = []
        for edge in edges:
            if not isinstance(cast(object, edge), tuple) or len(edge) != 2:
                raise TypeError(f"a pin edge is a (VirtualTime, bool) pair, not {edge!r}")
            at, level = edge
            if not isinstance(cast(object, at), VirtualTime):
                raise TypeError(f"a pin edge time is a VirtualTime, not {at!r}")
            if not isinstance(cast(object, level), bool):
                raise TypeError(f"a pin edge level is a bool, not {level!r}")
            if not 0 <= at.ps <= MAX_PS:
                raise ValueError(f"a pin edge at {at} leaves the 64-bit picosecond range")
            if times and at.ps < times[-1]:
                raise ValueError(f"pin edges are sorted by time, {at} follows a later edge")
            times.append(at.ps)
            levels.append(int(level))
        command = self._access.handle.command_gpio_edges(self.port, self.number, times, levels)
        post = self._access.post
        if post is None:
            raise RuntimeError(f"{self!r} belongs to no machine that posts commands")
        return post(command).mapped(lambda done: done[1])

    @property
    def mode(self) -> PinMode:
        """Mode the firmware configured."""
        return PinMode(self._access.handle.gpio_mode(self.port, self.number).value)

    @property
    def alternate(self) -> int:
        """Alternate function number."""
        return self._access.handle.gpio_alternate(self.port, self.number)

    @override
    def __repr__(self) -> str:
        return f"Pin({self.port}, {self.number})"


class AnalogInput:
    """One external ADC channel, `m.periph.ADC1.input(5)`, or of bank B,
    `m.periph.ADC.input(12, bank="B")`, through the ADC model.

    Setting `volts` drives the channel from outside the MCU, in whole microvolts: the board's
    analog drive of the channel's pad, `m.periph.GPIOx.pin(n).volts`, seen by every ADC channel
    on that pad. The drive is board state, kept across an MCU reset and restored by snapshots. A
    conversion reads the value in force when it ends: V x 2**N / VDDA at the N bits of the ADC,
    14 on the STM32U5 ADC1, 12 on the STM32H5 ADC1 and ADC2, and 12, 10, 8 or 6 by RES on the
    STM32L1 ADC, floored, saturated at VDDA, VDDA from `SupplyOptions`.
    While the machine is busy, every access raises MachineRunning outside its callbacks:
    `m.write((m.ref.periph.ADC1.input(5).volts, 1.5))` drives it at a block boundary then.
    Every access raises ConfigError at the call, parked or running, for a channel whose pad the
    part's package does not bond, outside the ADC's `bonded_channels` in the description, or
    `bonded_channels_b` for bank B. On the STM32L1 a conversion with ADC_CFG 1 reads the bank B
    drive of a channel on a pad of its own, the bank A drive of every other channel.
    """

    __slots__ = ("_access", "adc", "bank", "channel")

    def __init__(self, access: ViewAccess, adc: str, channel: int, bank: AnalogBank = "A") -> None:
        """View a channel. Use `m.periph.<ADCx>.input(n)` instead."""
        self._access = access
        self.adc = adc
        self.channel = channel
        self.bank: AnalogBank = bank

    @property
    def volts(self) -> float:
        """Voltage driven on the channel, 0.0 when never driven.

        Raises:
            TypeError: A set value is a bool or not a real number.
            ValueError: A set value is not a voltage from 0 to 4294.967295 V.
        """
        return self._access.handle.adc_input(self.adc, self.channel, native_bank(self.bank)) / 1e6

    @volts.setter
    def volts(self, value: float) -> None:
        self._access.handle.adc_drive(
            self.adc, self.channel, native_bank(self.bank), microvolts_of(value)
        )

    @override
    def __repr__(self) -> str:
        suffix = "b" if self.bank == "B" else ""
        return f"AnalogInput({self.adc}, {self.channel}{suffix})"


class RngEntropy:
    """The word source of the built-in RNG model, `m.periph.RNG.entropy`.

    Every value but `seed` is board state: kept across every reset kind and restored by
    snapshots. `seed` is configuration, checked through the config digest. On the STM32U5 and
    STM32H5, RM0456 section 48, a conditioning round takes its four words from `stuck` while it
    is set, else from the queue, else from the generator. On the STM32L4, RM0351 section 27,
    each phase produces one word from the same sources. While the machine is busy, every
    access raises MachineRunning outside its callbacks.

    Raises:
        ModelError: On any access, when the peripheral's model is not the built-in RNG.
    """

    __slots__ = ("_access", "rng")

    def __init__(self, access: ViewAccess, rng: str) -> None:
        """View a source. Use `m.periph.RNG.entropy` instead."""
        self._access = access
        self.rng = rng

    @property
    def seed(self) -> int:
        """Seed of the generator, `RngOptions.seed`."""
        return self._access.handle.rng_seed(self.rng)

    @property
    def drawn(self) -> int:
        """Generator position: generator words produced since the machine was built, skipped
        zeros included. Queued and stuck words do not move it. A word counts when the RNG
        produces it. On the STM32U5 and STM32H5, RM0456 48, up to 8 counted words are not yet
        read, held in the FIFO or the conditioning register. On the STM32L4, RM0351 27, at most
        1 is not yet read, the word in DR. The generator words after the ones the RNG holds
        start at this position."""
        return self._access.handle.rng_drawn(self.rng)

    @property
    def queued(self) -> int:
        """Queued words not yet produced."""
        return self._access.handle.rng_queued(self.rng)

    def queue(self, words: Iterable[int]) -> None:
        """Append words produced before the generator, in order, 0 included.

        Raises:
            TypeError: A word is a bool or not an int.
            ValueError: A word is outside 0 to 2**32 - 1, or the queue would hold more than
                2**16 words. Nothing is queued then.
        """
        checked = [checked_int("words", word, 0xFFFF_FFFF) for word in words]
        if len(checked) > MAX_QUEUED - self.queued:
            raise ValueError(
                f"words: at most {MAX_QUEUED} queued words, not {len(checked)} more on "
                f"{self.queued}"
            )
        self._access.handle.rng_queue(self.rng, checked)

    @property
    def stuck(self) -> int | None:
        """The word every new word takes, None when none is set. Words already in the FIFO
        and the conditioning register keep their values.

        Raises:
            TypeError: Set to a bool, or to neither an int nor None.
            ValueError: Set outside 0 to 2**32 - 1.
        """
        return self._access.handle.rng_stuck(self.rng)

    @stuck.setter
    def stuck(self, word: int | None) -> None:
        checked = None if word is None else checked_int("stuck", word, 0xFFFF_FFFF)
        self._access.handle.rng_set_stuck(self.rng, checked)

    @property
    def seed_fault(self) -> bool:
        """Whether the noise source fails. While True and the RNG runs, CR.RNGEN 1, CONDRST 0
        and its kernel clock running, SECS and SEIS set, the FIFO and the conditioning register
        empty and generation stops, RM0456 48.3.7. Setting it acts at once. SECS stays across
        every recovery while True. Set back to False, SECS clears after a CONDRST cycle with
        ARDIS 1, or 2 AHB plus 2 RNG cycles later with ARDIS 0, an assumption: RM0456 gives no
        auto-reset time. SEIS stays until firmware writes 0 or writes CONDRST 1. On the
        STM32L4, RM0351 27.3.7, SECS and SEIS set and DR empties. SECS clears only when
        firmware writes RNGEN 0, with no auto-reset and no CONDRST, inferred: RM0351 27.3.7
        gives the recovery sequence, not when SECS clears.

        Raises:
            TypeError: Set to anything but a bool.
        """
        return self._access.handle.rng_seed_fault(self.rng)

    @seed_fault.setter
    def seed_fault(self, fault: bool) -> None:
        self._access.handle.rng_set_seed_fault(self.rng, _checked_bool("seed_fault", fault))

    @property
    def clock_fault(self) -> bool:
        """Whether the clock checker sees a slow RNG clock. While True, CED 0, RNGEN 1 and the
        RNG bus clock enabled, CECS is 1, and each rise of CECS sets CEIS. Generation goes on,
        RM0456 48.3.7 on the STM32U5 and STM32H5, RM0351 27.3.7 as corrected by ES0250 2.15.1 on
        the STM32L4, where CECS is 1 below fHCLK / 16. CECS clears by itself when it is set back
        to False, CEIS stays until firmware writes 0.

        Raises:
            TypeError: Set to anything but a bool.
        """
        return self._access.handle.rng_clock_fault(self.rng)

    @clock_fault.setter
    def clock_fault(self, fault: bool) -> None:
        self._access.handle.rng_set_clock_fault(self.rng, _checked_bool("clock_fault", fault))

    @property
    def seed_fault_after(self) -> int | None:
        """Firmware reads of DR left before `seed_fault` becomes True, None when not armed.
        Only a CPU or DMA read that returns a word counts: a read of an empty FIFO returns 0
        and does not, nor does a host read. The read that reaches 0 returns its word, then the
        fault is set and this goes back to None: with 8, the firmware reads 8 good words and
        sees SECS next.

        Raises:
            TypeError: Set to a bool, or to neither an int nor None.
            ValueError: Set outside 1 to 2**64 - 1.
        """
        return self._access.handle.rng_seed_fault_after(self.rng)

    @seed_fault_after.setter
    def seed_fault_after(self, words: int | None) -> None:
        self._access.handle.rng_set_seed_fault_after(
            self.rng, _checked_count("seed_fault_after", words)
        )

    @property
    def clock_fault_after(self) -> int | None:
        """Firmware reads of DR left before `clock_fault` becomes True, None when not armed,
        counted as `seed_fault_after` counts.

        Raises:
            TypeError: Set to a bool, or to neither an int nor None.
            ValueError: Set outside 1 to 2**64 - 1.
        """
        return self._access.handle.rng_clock_fault_after(self.rng)

    @clock_fault_after.setter
    def clock_fault_after(self, words: int | None) -> None:
        self._access.handle.rng_set_clock_fault_after(
            self.rng, _checked_count("clock_fault_after", words)
        )

    @override
    def __repr__(self) -> str:
        return f"RngEntropy({self.rng})"


def _checked_bool(name: str, value: object) -> bool:
    if not isinstance(value, bool):
        raise TypeError(f"{name}: expected a bool, not {type(value).__qualname__}")
    return value


def _checked_count(name: str, value: object) -> int | None:
    if value is None:
        return None
    if isinstance(value, bool) or not isinstance(value, int):
        raise TypeError(f"{name}: expected an int or None, not {type(value).__qualname__}")
    if not 1 <= value <= (1 << 64) - 1:
        raise ValueError(f"{name}: expected 1 to {(1 << 64) - 1}, not {value}")
    return value


def microvolts_of(volts: object) -> int:
    """`volts` in whole microvolts.

    Raises:
        TypeError: `volts` is a bool or not a real number.
        ValueError: `volts` is not a voltage from 0 to 4294.967295 V.
    """
    if isinstance(volts, bool) or not isinstance(volts, numbers.Real):
        raise TypeError(f"volts takes a float, not {type(volts).__name__}")
    value = float(volts)
    microvolts = round(value * 1e6) if math.isfinite(value) else -1
    if not 0 <= microvolts <= 0xFFFF_FFFF:
        raise ValueError(f"{volts!r} V is not a voltage from 0 to 4294.967295 V")
    return microvolts


class Peripherals:
    """The peripherals of the description, by name: `m.periph.USART1.CR1.UE`."""

    __slots__ = ("_access", "_peripherals")

    def __init__(self, access: ViewAccess, description: PartDescription) -> None:
        self._access = access
        self._peripherals = {p.name: p for p in description.peripherals}

    def names(self) -> tuple[str, ...]:
        """Peripheral names, in description order."""
        return tuple(self._peripherals)

    def __getattr__(self, name: str) -> PeripheralView:
        peripheral = self._peripherals.get(name)
        if peripheral is None:
            raise AttributeError(f"the description has no peripheral {name}")
        return PeripheralView(self._access, peripheral)

    def __getitem__(self, name: str) -> PeripheralView:
        return self.__getattr__(name)

    def __iter__(self) -> Iterator[str]:
        return iter(self._peripherals)

    @override
    def __dir__(self) -> list[str]:
        return [*self._peripherals]
