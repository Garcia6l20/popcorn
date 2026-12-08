from pathlib import Path

from pcons import context

from popcorn_build.config import build_dir, project_dir
from popcorn_build.firmware import firmware
from popcorn_build.st_description import cached_st_description
from popcorn_build.testing import add_doctest, alias_bare_name, m33_variants, popcorn_libraries

project = context.current_project
here = Path(__file__).resolve().parent
core = project.get_target("popcorn_core")
core_static = project.get_target("popcorn_core_static")
obs = project.get_target("popcorn_obs")
obs_static = project.get_target("popcorn_obs_static")
obs_sources = str(project_dir / "native" / "src" / "obs")

branches_elf, branches_firmware = firmware("core", "branches")
mmio_elf, mmio_firmware = firmware("core", "mmio")
test_ranges = add_doctest(
    "obs-ranges",
    [here / "test_ranges.cpp"],
    [obs, core],
    env={"POPCORN_FW_BRANCHES": str(branches_elf)},
)
if branches_firmware is not None:
    test_ranges.depends(branches_firmware)

test_support = project.get_target("popcorn-test-support")
test_support_static = project.get_target("popcorn-test-support-static")
core_data = project_dir / "tests" / "data" / "core"
tb_firmware = {("obs", "tb"): firmware("obs", "tb")} | {
    ("core", name): firmware("core", name) for name in ("branches", "alu", "fnv")
}
test_tb_ranges = add_doctest(
    "obs-tb-ranges",
    [here / "test_tb_ranges.cpp"],
    [obs_static, test_support_static, core_static],
    env={
        "POPCORN_M33_DESC": str(core_data / "m33.json"),
        "POPCORN_M33_CODE_ALIAS_DESC": str(m33_variants()["m33_code_alias"]),
        **{f"POPCORN_FW_{name.upper()}": str(elf) for (_, name), (elf, _) in tb_firmware.items()},
    },
)
test_tb_ranges.private.include_dirs.extend(
    [obs_sources, str(project_dir / "native" / "src" / "arch" / "armv8m")]
)
for _, target in tb_firmware.values():
    if target is not None:
        test_tb_ranges.depends(target)

lines_elf, lines_firmware = firmware("obs", "lines")
cut_elf, cut_firmware = firmware("obs", "cut")
test_lcov = add_doctest(
    "obs-lcov",
    [here / "test_lcov.cpp"],
    [obs_static, test_support_static, core_static],
    env={
        "POPCORN_M33_DESC": str(core_data / "m33.json"),
        "POPCORN_FW_LINES": str(lines_elf),
        "POPCORN_FW_CUT": str(cut_elf),
        "POPCORN_PROJECT_DIR": str(project_dir),
        "POPCORN_OBS_SCRATCH": str(build_dir / "test-obs-scratch"),
    },
)
test_lcov.private.include_dirs.append(obs_sources)
for target in (lines_firmware, cut_firmware):
    if target is not None:
        test_lcov.depends(target)

test_pcov = add_doctest(
    "obs-pcov",
    [here / "test_pcov.cpp"],
    [obs, test_support, core],
    env={
        "POPCORN_M33_DESC": str(core_data / "m33.json"),
        "POPCORN_FW_BRANCHES": str(branches_elf),
        "POPCORN_FW_MMIO": str(mmio_elf),
        "POPCORN_OBS_SCRATCH": str(build_dir / "test-obs-scratch"),
    },
)
for target in (branches_firmware, mmio_firmware):
    if target is not None:
        test_pcov.depends(target)

test_drcov = add_doctest(
    "obs-drcov",
    [here / "test_drcov.cpp"],
    [obs, test_support, core],
    env={
        "POPCORN_M33_DESC": str(core_data / "m33.json"),
        "POPCORN_FW_LINES": str(lines_elf),
    },
)
if lines_firmware is not None:
    test_drcov.depends(lines_firmware)

periph_elf, periph_firmware = firmware("core", "periph")
cxx_names_elf, cxx_names_firmware = firmware("image", "cxx-names-debug")
test_pctr = add_doctest(
    "obs-pctr",
    [here / "test_pctr.cpp"],
    [obs, test_support, core],
    env={
        "POPCORN_M33_DESC": str(core_data / "m33.json"),
        "POPCORN_FW_PERIPH": str(periph_elf),
        "POPCORN_FW_ALU": str(tb_firmware[("core", "alu")][0]),
        "POPCORN_FW_CXX_NAMES": str(cxx_names_elf),
        "POPCORN_OBS_SCRATCH": str(build_dir / "test-obs-scratch"),
    },
)
for target in (periph_firmware, tb_firmware[("core", "alu")][1], cxx_names_firmware):
    if target is not None:
        test_pctr.depends(target)

u575_examples = project_dir / "examples" / "stm32u575"
test_profile_sink = add_doctest(
    "obs-profile-sink",
    [
        here / "test_profile_sink.cpp",
        here / "test_profile_sink_stacks.cpp",
        here / "test_profile_sink_records.cpp",
    ],
    [
        obs_static,
        test_support_static,
        *popcorn_libraries("devices", "stm32", "usb", "armv8m", "core", static=True),
    ],
    env={
        "POPCORN_U575_DESC": str(cached_st_description("STM32U575QGIx", "POPCORN_U575_DESC")),
        "POPCORN_FW_TIM_TICKS": str(u575_examples / "tim" / "prebuilt" / "tim_ticks.elf"),
        "POPCORN_FW_SPI_FLASH": str(u575_examples / "spi" / "prebuilt" / "spi_flash.elf"),
        "POPCORN_FW_GPDMA_UART": str(u575_examples / "gpdma" / "prebuilt" / "gpdma_uart.elf"),
        "POPCORN_OBS_SCRATCH": str(build_dir / "test-obs-scratch"),
    },
)
test_profile_sink.private.include_dirs.append(obs_sources)

obs_probe = project.Program(
    "obs-probe", project.default_environment, sources=[here / "obs_probe.cpp"]
)
for dep in (obs, test_support, core):
    obs_probe.link(dep)
alias_bare_name(obs_probe)
