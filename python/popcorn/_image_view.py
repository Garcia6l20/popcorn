"""Variables of the loaded ELF files as the firmware starts from them, `m.image.var("gains")`."""

from __future__ import annotations

import difflib
import functools
from collections.abc import Sequence
from dataclasses import dataclass
from pathlib import Path
from typing import TYPE_CHECKING, override

from popcorn._constants import Constants
from popcorn._dwarf_views import Var
from popcorn._errors import ImageError, SymbolError
from popcorn._image import symbol_of

if TYPE_CHECKING:
    from popcorn._image import Image, Symbol
    from popcorn.image.dwarf import DebugInfo, Variable


@dataclass(frozen=True, slots=True)
class _Loadable:
    start: int
    data: bytes
    memory_size: int


@functools.lru_cache(maxsize=4)
def _loadables(resolved: str, mtime_ns: int, size: int) -> tuple[_Loadable, ...]:
    from elftools.common.exceptions import ELFError
    from elftools.elf.elffile import ELFFile

    try:
        with Path(resolved).open("rb") as stream:
            elf = ELFFile(stream)
            return tuple(
                _Loadable(int(s["p_vaddr"]), s.data()[: s["p_filesz"]], int(s["p_memsz"]))
                for s in elf.iter_segments()
                if s["p_type"] == "PT_LOAD"
            )
    except (OSError, ELFError) as error:
        raise ImageError(f"cannot read {resolved}: {error}") from error


class _ElfBytes:
    """The initial bytes of an ELF's PT_LOAD segments at their virtual addresses, zero past the
    file bytes up to the memory size. Read-only."""

    __slots__ = ("_loadables", "_path")

    def __init__(self, path: Path) -> None:
        resolved = path.resolve()
        try:
            stat = resolved.stat()
        except OSError as error:
            raise ImageError(f"cannot read {path}: {error}") from error
        self._path = path
        self._loadables = _loadables(str(resolved), stat.st_mtime_ns, stat.st_size)

    def read(self, address: int, size: int) -> bytes:
        end = address + size
        for index, loadable in enumerate(self._loadables):
            if loadable.start <= address and end <= loadable.start + loadable.memory_size:
                offset = address - loadable.start
                data = loadable.data[offset : offset + size]
                return data + bytes(size - len(data))
            if address < loadable.start + loadable.memory_size and loadable.start < end:
                raise ImageError(
                    f"{size} bytes at {address:#010x} cross the edge of loadable segment"
                    f" {index} of {self._path}",
                    segment=str(index),
                    address=address,
                )
        raise ImageError(
            f"{size} bytes at {address:#010x} lie in no loadable segment of {self._path}",
            address=address,
        )

    def write(self, address: int, data: bytes) -> None:
        raise TypeError("an image view is read-only, write the machine through m.mem or m.write")

    def write_masked(self, address: int, mask: bytes, data: bytes) -> None:
        self.write(address, data)


def debug_infos(images: Sequence[Image]) -> list[tuple[Image, DebugInfo]]:
    """The DWARF of each ELF image that has some, in load order."""
    from popcorn.image.dwarf import DebugInfoError, load_debug_info

    infos: list[tuple[Image, DebugInfo]] = []
    for image in images:
        if image.path is not None and image.path.suffix != ".hex" and image.segments:
            try:
                infos.append((image, load_debug_info(image.path)))
            except DebugInfoError:
                continue
    return infos


def selected_images(images: Sequence[Image], name: str | None) -> list[Image]:
    """`images`, or the one named `name`.

    Raises:
        SymbolError: No image has the name, naming the images that have one.
    """
    if name is None:
        return list(images)
    chosen = [image for image in images if image.name == name]
    if not chosen:
        names = [image.name for image in images if image.name is not None]
        listed = ", ".join(names) if names else "none"
        raise SymbolError(
            f"no image named {name}, the image names are: {listed}",
            name=name,
            close_matches=names,
        )
    return chosen


EXACT, DEMANGLED, QUALIFIED = 0, 1, 2


def resolve_symbol(images: Sequence[Image], name: str) -> tuple[Image, Symbol]:
    """The symbol `name` names in `images`, the last loaded image first within each form.

    A name is tried as the exact ELF name over every image, then as the demangled text over
    every image, then as the qualified name without parameters. The first image whose form
    matches decides, and an ambiguity there is raised at once.

    Raises:
        SymbolError: No image has the name, with the close matches of the last image, or several
            symbols of the deciding image have it.
    """
    for tier in (EXACT, DEMANGLED, QUALIFIED):
        for image in reversed(images):
            found = image.native.find(name, tier)
            if found is not None:
                return image, symbol_of(found)
    if not images:
        raise SymbolError(f"no image loaded to look up {name}", name=name)
    return images[-1], images[-1].lookup(name)


def find_variable(images: Sequence[Image], name: str) -> tuple[Image, DebugInfo, Variable]:
    """The module-scope variable `name`, the last loaded image first.

    The name is tried as a key of `DebugInfo.variables` first: a C name or a mangled C++ name.
    Otherwise it is resolved as `resolve_symbol` does, with the exact, demangled and qualified
    forms of the ELF symbol table, and the variable at the symbol's address is the result.

    Raises:
        SymbolError: No image declares the variable, with close matches, or several symbols have
            the name, or the symbol is not a variable of its image's debug information: a function,
            a symbol of size 0 such as a linker's `_sdata`, or a local static.
    """
    infos = debug_infos(images)
    for image, info in reversed(infos):
        variable = info.variables.get(name)
        if variable is not None:
            return image, info, variable
    try:
        image, symbol = resolve_symbol(images, name)
    except SymbolError as error:
        if error.ambiguous or not images:
            raise
        close = _close_variables(name, infos)
        raise SymbolError(
            f"no variable {name} in the loaded images, close matches: {', '.join(close)}",
            name=name,
            close_matches=close,
        ) from error
    info = next((held for loaded, held in infos if loaded is image), None)
    if info is None:
        raise SymbolError(
            f"symbol {name} has no debug information, it is at {symbol.value:#010x}", name=name
        )
    variable = None if symbol.function or symbol.size == 0 else info.variables_at.get(symbol.value)
    if variable is None:
        raise SymbolError(
            f"symbol {name} is not a module-scope variable of the debug information, it is at"
            f" {symbol.value:#010x}",
            name=name,
        )
    return image, info, variable


def _close_variables(name: str, infos: Sequence[tuple[Image, DebugInfo]]) -> list[str]:
    known = {
        symbol.display_name
        for image, info in infos
        for symbol in image.symbols
        if not symbol.function and symbol.size != 0 and symbol.value in info.variables_at
    }
    known.update(key for _, info in infos for key in info.variables)
    return difflib.get_close_matches(name, sorted(known), n=5)


class ImageView:
    """The loaded ELF files as the firmware starts from them, `m.image`: variables typed from
    DWARF, read from the files, never from the machine.

    Readable parked or running, from any thread: it reads no machine state. A variable's value
    is its initializer: right for `const` data and lookup tables in flash, and for the value a
    `.data` variable starts with. Wrong for anything the firmware writes, `.bss` reads 0 and a
    variable set at runtime reads its initializer. Use `m.var` parked or `m.ref.var` running for
    those. Writes raise TypeError.
    """

    __slots__ = ("_images",)

    def __init__(self, images: Sequence[Image]) -> None:
        """View `images`. Use `Machine.image` instead."""
        self._images = tuple(images)

    def var(self, name: str, image: str | None = None) -> Var:
        """A module-scope variable of the loaded ELF images as their files hold it, the last
        loaded image first, or of the image named `image` alone, as `Machine.var` looks it up.
        The file is read now: a file rebuilt since the load gives its new bytes.

        Args:
            name: The variable name.
            image: The image to look in, all loaded images by default.

        Raises:
            SymbolError: No loaded image declares the variable, with close matches, several
                symbols have the name, the symbol has no debug information, or no image is
                named `image`.
            ImageError: The file cannot be read, or, from a read, the variable lies in no
                loadable segment of its file.
        """
        found, info, variable = find_variable(selected_images(self._images, image), name)
        image_path = found.path
        assert image_path is not None
        return Var(_ElfBytes(image_path), info, variable.type, variable.address, name)

    @property
    def constants(self) -> Constants:
        """The enumerators and enum types the DWARF of the loaded ELF images declares, read
        from their files at each lookup, never from the machine: parked or running, from any
        thread. See `Constants`."""
        return Constants(
            _files=[
                (f"images[{i}].path", image.path)
                for i, image in enumerate(self._images)
                if image.is_elf and image.path is not None
            ]
        )

    @override
    def __repr__(self) -> str:
        return f"ImageView(images={len(self._images)})"
