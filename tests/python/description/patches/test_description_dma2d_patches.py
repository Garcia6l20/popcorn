"""The DMA2D patch of the STM32U575 and STM32U585 against the RM0456 chapter 19 registers."""

from pathlib import Path

import pytest
from popcorn.stm32.description._cubemx import read_part, read_rzone
from popcorn.stm32.description._model import Access, PeripheralDesc, WriteEffect
from popcorn.stm32.description._patches import PatchTarget, apply_patches, load_patches
from popcorn.stm32.description._sources import Sources
from popcorn.stm32.description._svd import expand_svd

from ..conftest import target_from_svd, target_peripheral

pytestmark = pytest.mark.timeout(30)

PATCH_DIR = Path(__file__).parents[4] / "python" / "popcorn" / "stm32" / "description" / "patches"
DMA2D_PATCH = PATCH_DIR / "stm32u5_dma2d.toml"
U5_PATCHES = [
    PATCH_DIR / name
    for name in ("stm32u5.toml", "stm32u57x.toml", "stm32u57x_otg.toml", "stm32u5_enr_resets.toml")
]


@pytest.fixture(scope="module")
def patched(u575_sources: Sources, st_svd_u575: Path, st_cubemx_db: Path) -> PatchTarget:
    def build(files: list[Path]) -> PatchTarget:
        device = expand_svd(st_svd_u575.read_bytes(), file=str(st_svd_u575))
        part = read_part(
            (st_cubemx_db / "mcu" / "STM32U575QGIx.xml").read_bytes(), file="STM32U575QGIx.xml"
        )
        target = target_from_svd(device, {ip.instance: ip for ip in part.ips})
        assert u575_sources.rzone is not None
        target.regions = read_rzone(
            u575_sources.rzone.read_bytes(), file=str(u575_sources.rzone)
        ).regions
        target.db_part = part
        apply_patches(load_patches(files, part="STM32U575QGIx", svd_name="STM32U575.svd"), target)
        return target

    return build([*U5_PATCHES, DMA2D_PATCH])


def _fields(peripheral: PeripheralDesc, register: str) -> dict[str, tuple[int, int, str, str]]:
    reg = next(r for r in peripheral.registers if r.name == register)
    return {f.name: (f.lsb, f.width, f.acc.value, f.on_write.value) for f in reg.fields}


INSTANCES = ["DMA2D", "SEC_DMA2D"]


def _reset(peripheral: PeripheralDesc, register: str) -> int:
    return next(r for r in peripheral.registers if r.name == register).reset


@pytest.mark.parametrize("instance", INSTANCES)
def test_opfccr_sb_sits_at_bit_8(patched: PatchTarget, instance: str) -> None:
    peripheral = target_peripheral(patched, instance)
    assert _reset(peripheral, "OPFCCR") == 0
    fields = _fields(peripheral, "OPFCCR")
    assert fields["SB"] == (8, 1, "read_write", "modify")
    assert {name: bits[:2] for name, bits in fields.items()} == {
        "RBS": (21, 1),
        "AI": (20, 1),
        "SB": (8, 1),
        "CM": (0, 3),
    }


@pytest.mark.parametrize("instance", INSTANCES)
@pytest.mark.parametrize("register", ["OCOLR_RGB888", "FGCLUT", "BGCLUT"])
def test_the_alpha_field_is_spelled_alpha(
    patched: PatchTarget, instance: str, register: str
) -> None:
    fields = _fields(target_peripheral(patched, instance), register)
    assert "APLHA" not in fields
    assert fields["ALPHA"][:2] == (24, 8)


@pytest.mark.parametrize("instance", INSTANCES)
@pytest.mark.parametrize(
    ("register", "names"),
    [("CR", ["START", "ABORT"]), ("FGPFCCR", ["START"]), ("BGPFCCR", ["START"])],
)
def test_start_and_abort_are_read_and_set(
    patched: PatchTarget, instance: str, register: str, names: list[str]
) -> None:
    fields = _fields(target_peripheral(patched, instance), register)
    for name in names:
        assert fields[name][2:] == (Access.READ_WRITE.value, WriteEffect.ONE_TO_SET.value)


def test_susp_keeps_its_plain_write(patched: PatchTarget) -> None:
    assert _fields(target_peripheral(patched, "DMA2D"), "CR")["SUSP"][2:] == (
        "read_write",
        "modify",
    )


_PAIRS = {
    "CCEIF": "CEIF",
    "CCTCIF": "CTCIF",
    "CAECIF": "CAEIF",
    "CTWIF": "TWIF",
    "CTCIF": "TCIF",
    "CTEIF": "TEIF",
}


@pytest.mark.parametrize("instance", INSTANCES)
def test_ifcr_clears_the_isr_flag_it_names(patched: PatchTarget, instance: str) -> None:
    peripheral = target_peripheral(patched, instance)
    ifcr = _fields(peripheral, "IFCR")
    assert {name: bits[3] for name, bits in ifcr.items()} == dict.fromkeys(
        _PAIRS, WriteEffect.ONE_TO_CLEAR.value
    )
    assert {
        (c.reg, c.field, c.target_reg, c.target_field, c.effect.value)
        for c in peripheral.cross_rules
    } == {("IFCR", clear, "ISR", flag, "clear") for clear, flag in _PAIRS.items()}


@pytest.mark.parametrize(
    ("part", "svd", "applies"),
    [
        ("STM32U575QGIx", "STM32U575.svd", True),
        ("STM32U585AIIx", "STM32U585.svd", True),
        ("STM32U595AIHx", "STM32U595.svd", False),
        ("STM32U599NJHxQ", "STM32U599.svd", False),
        ("STM32U5A5AJHx", "STM32U5A5.svd", False),
        ("STM32U5F7VJTx", "STM32U5F7.svd", False),
    ],
)
def test_the_patch_serves_the_u575_and_u585_only(part: str, svd: str, applies: bool) -> None:
    """The SVDs of the U595, U599, U5A5 and U5F7 carry the same defects: a line shipped for one
    widens `[match]` and moves its row here to True."""
    assert bool(load_patches([DMA2D_PATCH], part=part, svd_name=svd)) is applies
