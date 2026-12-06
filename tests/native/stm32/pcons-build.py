from pathlib import Path

from pcons import context

from popcorn_build.config import VARIANT, project_dir
from popcorn_build.firmware import firmware
from popcorn_build.st_description import cached_st_description
from popcorn_build.testing import add_doctest, alias_bare_name, popcorn_libraries

here = Path(__file__).resolve().parent
project = context.current_project
areas = ("stm32", "usb", "armv8m", "core")
shared = popcorn_libraries(*areas)
static = popcorn_libraries(*areas, static=True)
with_devices = popcorn_libraries("devices", *areas)
core_static = popcorn_libraries("core", static=True)[0]
static_with_devices = popcorn_libraries("devices", *areas, static=True)
private_dir = project_dir / "native" / "src" / "periph" / "stm32"
periph_data = project_dir / "tests" / "data" / "periph"

u575 = cached_st_description("STM32U575QGIx", "POPCORN_U575_DESC")
u575cgu = cached_st_description("STM32U575CGUx", "POPCORN_U575CGU_DESC")
u585 = cached_st_description("STM32U585AIIx", "POPCORN_U585_DESC")
h573 = cached_st_description("STM32H573AIIx", "POPCORN_H573_DESC")
l152re = cached_st_description("STM32L152RETx", "POPCORN_L152RE_DESC")
l152rb = cached_st_description("STM32L152RBTx", "POPCORN_L152RB_DESC")
l152rc = cached_st_description("STM32L152RCTx", "POPCORN_L152RC_DESC")
l152rba = cached_st_description("STM32L152RBTxA", "POPCORN_L152RBA_DESC")
l152rca = cached_st_description("STM32L152RCTxA", "POPCORN_L152RCA_DESC")
l152rd = cached_st_description("STM32L152RDTx", "POPCORN_L152RD_DESC")
l476rc = cached_st_description("STM32L476RCTx", "POPCORN_L476RC_DESC")
l4_class = {
    variable: cached_st_description(part, variable)
    for part, variable in (
        ("STM32L471RGTx", "POPCORN_L471RG_DESC"),
        ("STM32L475RGTx", "POPCORN_L475RG_DESC"),
        ("STM32L486RGTx", "POPCORN_L486RG_DESC"),
    )
}
u575_2m = cached_st_description("STM32U575ZITxQ", "POPCORN_U575_2M_DESC")
h5_1m = cached_st_description("STM32H563ZGTx", "POPCORN_H5_1M_DESC")
firmwares = {
    name: firmware("periph", name)
    for name in (
        "boot_ll",
        "rcc_ll",
        "pwr_ll",
        "flash_ll",
        "cache_ll",
        "gpio_ll",
        "gpdma_ll",
        "usart_ll",
        "tim_ll",
        "iwdg_ll",
        "rtc_ll",
        "spi_ll",
        "i2c_ll",
        "sai_ll",
        "irq_ll",
        "hash_ll",
        "rng_ll",
        "lptim_ll",
        "cordic_ll",
        "fmac_ll",
        "dma2d_ll",
    )
}
h573_firmwares = {
    name: firmware("periph", name)
    for name in (
        "h573_boot_ll",
        "h573_rcc_ll",
        "h573_pwr_ll",
        "h573_flash_ll",
        "h573_i2c_ll",
        "h573_cordic_ll",
        "h573_fmac_ll",
    )
}
h573_env = {
    "POPCORN_H573_DESC": str(h573),
    **{f"POPCORN_FW_{name.upper()}": str(elf) for name, (elf, _) in h573_firmwares.items()},
}
l1_firmwares = {
    name: firmware("periph", name)
    for name in (
        "l152xe_l1_smoke",
        "l152xb_l1_smoke",
        "l152xe_l1_rcc_ll",
        "l152xb_l1_rcc_ll",
        "l152xe_l1_pwr_ll",
        "l152xe_l1_gpio_ll",
        "l152xe_l1_exti_ll",
        "l152xb_l1_exti_ll",
        "l152xe_l1_flash_ll",
        "l152xb_l1_flash_ll",
        "l152xc_l1_flash_ll",
        "l152xe_l1_dma_ll",
        "l152xb_l1_dma_ll",
        "l152xe_l1_usart_ll",
        "l152xb_l1_usart_ll",
        "l152xe_l1_spi_ll",
        "l152xb_l1_spi_ll",
        "l152xe_l1_i2c_ll",
        "l152xb_l1_i2c_ll",
        "l152xe_l1_tim_ll",
        "l152xb_l1_tim_ll",
        "l152xe_l1_iwdg_ll",
        "l152xe_l1_wwdg_ll",
        "l152xe_l1_crc_ll",
        "l152xe_l1_rtc_ll",
        "l152xb_l1_rtc_ll",
        "l152xe_l1_adc_ll",
        "l152xb_l1_adc_ll",
    )
}
l1_env = {
    "POPCORN_L152RE_DESC": str(l152re),
    "POPCORN_L152RB_DESC": str(l152rb),
    "POPCORN_L152RC_DESC": str(l152rc),
    "POPCORN_L152RBA_DESC": str(l152rba),
    "POPCORN_L152RCA_DESC": str(l152rca),
    "POPCORN_L152RD_DESC": str(l152rd),
    **{f"POPCORN_FW_{name.upper()}": str(elf) for name, (elf, _) in l1_firmwares.items()},
}
l4_firmwares = {
    name: firmware("periph", name)
    for name in (
        "l476_l4_smoke",
        "l476_l4_rcc_ll",
        "l476_l4_pwr_ll",
        "l476_l4_flash_ll",
        "l476_l4_gpio_ll",
        "l476_l4_exti_ll",
        "l476_l4_syscfg_hal",
        "l476_l4_dma_ll",
        "l476_l4_tim_ll",
        "l476_l4_lptim_ll",
        "l476_l4_usart_ll",
        "l476_l4_usart_hal",
        "l476_l4_i2c_ll",
        "l476_l4_i2c_hal",
        "l476_l4_iwdg_ll",
        "l476_l4_wwdg_ll",
        "l476_l4_crc_ll",
        "l476_l4_rtc_ll",
        "l476_l4_sai_ll",
        "l476_l4_spi_ll",
        "l476_l4_adc_ll",
        "l476_l4_rng_ll",
        "l476_l4_rng_hal",
        "l476_l4_dac_ll",
    )
}
l4_env = {
    "POPCORN_L476RC_DESC": str(l476rc),
    **{f"POPCORN_FW_{name.upper()}": str(elf) for name, (elf, _) in l4_firmwares.items()},
}
u575_env = {
    "POPCORN_U575_DESC": str(u575),
    "POPCORN_U575CGU_DESC": str(u575cgu),
    "POPCORN_U585_DESC": str(u585),
    **{f"POPCORN_FW_{name.upper()}": str(elf) for name, (elf, _) in firmwares.items()},
    **h573_env,
    "POPCORN_MDF_VECTORS": str(periph_data / "mdf"),
    "POPCORN_FW_USB_CDC": str(
        project_dir / "examples" / "stm32u575" / "usb_cdc" / "prebuilt" / "usb_cdc.elf"
    ),
}

base = add_doctest(
    "stm32-base",
    [here / "test_base.cpp"],
    static,
    env={"POPCORN_STM32_BASE_DESC": str(periph_data / "stm32_base.json")},
)
base.private.include_dirs.append(private_dir)

ecc_code = add_doctest("stm32-ecc-code", [here / "test_ecc_code.cpp"], static)
ecc_code.private.include_dirs.append(private_dir)

dfilter_chain = add_doctest(
    "stm32-dfilter-chain",
    [here / "test_dfilter_chain.cpp"],
    static,
    env={"POPCORN_MDF_VECTORS": str(periph_data / "mdf")},
)
dfilter_chain.private.include_dirs.append(private_dir)

cordic_engine = add_doctest("stm32-cordic-engine", [here / "test_cordic_engine.cpp"], static)
cordic_engine.private.include_dirs.append(private_dir)

dma2d_engine = add_doctest("stm32-dma2d-engine", [here / "test_dma2d_engine.cpp"], static)
dma2d_engine.private.include_dirs.append(private_dir)

fmac_filter = add_doctest("stm32-fmac-filter", [here / "test_fmac_filter.cpp"], static)
fmac_filter.private.include_dirs.append(private_dir)

add_doctest("stm32-at25sf", [here / "test_at25sf.cpp"], with_devices)
add_doctest("stm32-i2c-devices", [here / "test_i2c_devices.cpp"], with_devices)

u575_programs = [
    add_doctest(
        name,
        [here / source],
        static_with_devices if name in ("stm32-spi", "stm32-i2c") else static,
        env=u575_env,
        register=u575 is not None,
    )
    for name, source in (
        ("stm32-attach-u575", "test_attach_u575.cpp"),
        ("stm32-rcc", "test_rcc_u5.cpp"),
        ("stm32-caches", "test_caches_u5.cpp"),
        ("stm32-power", "test_power_u5.cpp"),
        ("stm32-flash", "test_flash_u5.cpp"),
        ("stm32-flash-secure", "test_flash_secure.cpp"),
        ("stm32-gpio", "test_gpio_u5.cpp"),
        ("stm32-gpdma", "test_gpdma_u5.cpp"),
        ("stm32-lpdma", "test_lpdma.cpp"),
        ("stm32-dma-routing", "test_dma_routing.cpp"),
        ("stm32-usart", "test_usart_u5.cpp"),
        ("stm32-tim", "test_tim_u5.cpp"),
        ("stm32-iwdg", "test_iwdg_u5.cpp"),
        ("stm32-wwdg-u5", "test_wwdg_u5.cpp"),
        ("stm32-dac-u5", "test_dac_u5.cpp"),
        ("stm32-cordic-u5", "test_cordic_u5.cpp"),
        ("stm32-fmac-u5", "test_fmac_u5.cpp"),
        ("stm32-dma2d", "test_dma2d_u5.cpp"),
        ("stm32-dma2d-pfc", "test_dma2d_pfc_u5.cpp"),
        ("stm32-dma2d-clut", "test_dma2d_clut_u5.cpp"),
        ("stm32-lptim-v2", "test_lptim_u5.cpp"),
        ("stm32-rtc", "test_rtc_u5.cpp"),
        ("stm32-spi", "test_spi_u5.cpp"),
        ("stm32-i2c", "test_i2c_u5.cpp"),
        ("stm32-sai", "test_sai_u5.cpp"),
        ("stm32-mdf", "test_mdf_u5.cpp"),
        ("stm32-adf", "test_adf.cpp"),
        ("stm32-otg-fs", "test_otg_fs_u5.cpp"),
        ("stm32-otg-fs-device", "test_otg_fs_device.cpp"),
        ("stm32-otg-fs-host", "test_otg_fs_host.cpp"),
        ("stm32-adc", "test_adc_u5.cpp"),
        ("stm32-adc4", "test_adc4.cpp"),
        ("stm32-dbgmcu", "test_dbgmcu_u5.cpp"),
        ("stm32-crc", "test_crc_u5.cpp"),
        ("stm32-lpgpio", "test_lpgpio.cpp"),
        ("stm32-crs", "test_crs_u5.cpp"),
        ("stm32-hash", "test_hash_u5.cpp"),
        ("stm32-rng", "test_rng_u5.cpp"),
        ("stm32-vrefbuf", "test_vrefbuf_u5.cpp"),
        ("stm32-ramcfg", "test_ramcfg_u5.cpp"),
        ("stm32-gtzc", "test_gtzc_u5.cpp"),
        ("stm32-tz-aware", "test_tz_aware.cpp"),
        ("stm32-smc", "test_smc.cpp"),
        ("stm32-engine-counters", "test_engine_counters.cpp"),
        ("stm32-h5-names", "test_h5_names.cpp"),
    )
]
for program in u575_programs:
    program.private.include_dirs.append(private_dir)
    for _, target in (*firmwares.values(), h573_firmwares["h573_i2c_ll"]):
        if target is not None:
            program.depends(target)

attach_h573 = add_doctest(
    "stm32-attach-h573",
    [here / "test_attach_h573.cpp"],
    static,
    env=h573_env,
    register=h573 is not None,
)
attach_h573.private.include_dirs.append(private_dir)
for _, target in h573_firmwares.values():
    if target is not None:
        attach_h573.depends(target)

rcc_h573 = add_doctest(
    "stm32-rcc-h573",
    [here / "test_rcc_h573.cpp"],
    static,
    env=h573_env,
    register=h573 is not None,
)
rcc_h573.private.include_dirs.append(private_dir)
for _, target in h573_firmwares.values():
    if target is not None:
        rcc_h573.depends(target)

power_h573 = add_doctest(
    "stm32-power-h573",
    [here / "test_power_h573.cpp"],
    static,
    env=h573_env,
    register=h573 is not None,
)
power_h573.private.include_dirs.append(private_dir)
for _, target in h573_firmwares.values():
    if target is not None:
        power_h573.depends(target)

wwdg_h573 = add_doctest(
    "stm32-wwdg-h5",
    [here / "test_wwdg_h5.cpp"],
    static,
    env=h573_env,
    register=h573 is not None,
)
wwdg_h573.private.include_dirs.append(private_dir)
for _, target in h573_firmwares.values():
    if target is not None:
        wwdg_h573.depends(target)

cordic_h573 = add_doctest(
    "stm32-cordic-h5",
    [here / "test_cordic_h5.cpp"],
    static,
    env=h573_env,
    register=h573 is not None,
)
cordic_h573.private.include_dirs.append(private_dir)
for _, target in h573_firmwares.values():
    if target is not None:
        cordic_h573.depends(target)

fmac_h573 = add_doctest(
    "stm32-fmac-h5",
    [here / "test_fmac_h5.cpp"],
    static,
    env=h573_env,
    register=h573 is not None,
)
fmac_h573.private.include_dirs.append(private_dir)
for _, target in h573_firmwares.values():
    if target is not None:
        fmac_h573.depends(target)

dac_h573 = add_doctest(
    "stm32-dac-h5",
    [here / "test_dac_h5.cpp"],
    static,
    env=h573_env,
    register=h573 is not None,
)
dac_h573.private.include_dirs.append(private_dir)
for _, target in h573_firmwares.values():
    if target is not None:
        dac_h573.depends(target)

vrefbuf_h573 = add_doctest(
    "stm32-vrefbuf-h5",
    [here / "test_vrefbuf_h5.cpp"],
    static,
    env=h573_env,
    register=h573 is not None,
)
vrefbuf_h573.private.include_dirs.append(private_dir)
for _, target in h573_firmwares.values():
    if target is not None:
        vrefbuf_h573.depends(target)

dts_h573 = add_doctest(
    "stm32-dts-h5",
    [here / "test_dts_h5.cpp"],
    static,
    env=h573_env,
    register=h573 is not None,
)
dts_h573.private.include_dirs.append(private_dir)
for _, target in h573_firmwares.values():
    if target is not None:
        dts_h573.depends(target)

ramcfg_h573 = add_doctest(
    "stm32-ramcfg-h5",
    [here / "test_ramcfg_h5.cpp"],
    static,
    env=h573_env,
    register=h573 is not None,
)
ramcfg_h573.private.include_dirs.append(private_dir)
for _, target in h573_firmwares.values():
    if target is not None:
        ramcfg_h573.depends(target)

lptim_u5h5_h573 = add_doctest(
    "stm32-lptim-v2-h5",
    [here / "test_lptim_h5.cpp"],
    static,
    env=h573_env,
    register=h573 is not None,
)
lptim_u5h5_h573.private.include_dirs.append(private_dir)
for _, target in h573_firmwares.values():
    if target is not None:
        lptim_u5h5_h573.depends(target)

flash_h573 = add_doctest(
    "stm32-flash-h573",
    [here / "test_flash_h573.cpp"],
    static,
    env=h573_env,
    register=h573 is not None,
)
flash_h573.private.include_dirs.append(private_dir)
for _, target in h573_firmwares.values():
    if target is not None:
        flash_h573.depends(target)

smoke_l1 = add_doctest(
    "stm32-smoke-l1",
    [here / "test_smoke_l1.cpp"],
    static,
    env=l1_env,
    register=l152re is not None and l152rb is not None,
)
smoke_l1.private.include_dirs.append(private_dir)
for _, target in l1_firmwares.values():
    if target is not None:
        smoke_l1.depends(target)

smoke_l4 = add_doctest(
    "stm32-smoke-l4",
    [here / "test_smoke_l4.cpp"],
    static,
    env=l4_env,
    register=l476rc is not None,
)
smoke_l4.private.include_dirs.append(private_dir)
for _, target in l4_firmwares.values():
    if target is not None:
        smoke_l4.depends(target)

for program, source in (
    ("stm32-rcc-l4", "test_rcc_l4.cpp"),
    ("stm32-power-l4", "test_power_l4.cpp"),
    ("stm32-flash-l4", "test_flash_l4.cpp"),
    ("stm32-gpio-l4", "test_gpio_l4.cpp"),
    ("stm32-exti-l4", "test_exti_l4.cpp"),
    ("stm32-dma-l4", "test_dma_l4.cpp"),
    ("stm32-tim-l4", "test_tim_l4.cpp"),
    ("stm32-spi-l4", "test_spi_l4.cpp"),
    ("stm32-lptim-l4", "test_lptim_l4.cpp"),
    ("stm32-dac-l4", "test_dac_l4.cpp"),
    ("stm32-sai-l4", "test_sai_l4.cpp"),
    ("stm32-usart-l4", "test_usart_l4.cpp"),
    ("stm32-i2c-l4", "test_i2c_l4.cpp"),
    ("stm32-iwdg-l4", "test_iwdg_l4.cpp"),
    ("stm32-wwdg-l4", "test_wwdg_l4.cpp"),
    ("stm32-crc-l4", "test_crc_l4.cpp"),
    ("stm32-otg-fs-l4", "test_otg_fs_l4.cpp"),
    ("stm32-rtc-l4", "test_rtc_l4.cpp"),
    ("stm32-adc-l4", "test_adc_l4.cpp"),
    ("stm32-rng-l4", "test_rng_l4.cpp"),
    ("stm32-vrefbuf-l4", "test_vrefbuf_l4.cpp"),
):
    l4_test = add_doctest(
        program,
        [here / source],
        static_with_devices if program == "stm32-i2c-l4" else static,
        env=l4_env,
        register=l476rc is not None,
    )
    l4_test.private.include_dirs.append(private_dir)
    for _, target in l4_firmwares.values():
        if target is not None:
            l4_test.depends(target)

spi_l4_class = add_doctest(
    "stm32-spi-l4-class",
    [here / "test_spi_l4_class.cpp"],
    static,
    env={
        **{variable: str(path) for variable, path in l4_class.items()},
        "POPCORN_FW_L476_L4_SPI_LL": str(l4_firmwares["l476_l4_spi_ll"][0]),
    },
    register=all(path is not None for path in l4_class.values()),
)
if (spi_ll_target := l4_firmwares["l476_l4_spi_ll"][1]) is not None:
    spi_l4_class.depends(spi_ll_target)

for program, source in (
    ("stm32-rcc-l1", "test_rcc_l1.cpp"),
    ("stm32-power-l1", "test_power_l1.cpp"),
    ("stm32-gpio-l1", "test_gpio_l1.cpp"),
    ("stm32-exti-l1", "test_exti_l1.cpp"),
    ("stm32-flash-l1", "test_flash_l1.cpp"),
    ("stm32-dma-l1", "test_dma_l1.cpp"),
    ("stm32-usart-l1", "test_usart_l1.cpp"),
    ("stm32-spi-l1", "test_spi_l1.cpp"),
    ("stm32-i2c-l1", "test_i2c_l1.cpp"),
    ("stm32-tim-l1", "test_tim_l1.cpp"),
    ("stm32-iwdg-l1", "test_iwdg_l1.cpp"),
    ("stm32-dac-l1", "test_dac_l1.cpp"),
    ("stm32-wwdg-l1", "test_wwdg_l1.cpp"),
    ("stm32-crc-l1", "test_crc_l1.cpp"),
    ("stm32-rtc-l1", "test_rtc_l1.cpp"),
    ("stm32-adc-l1", "test_adc_l1.cpp"),
    ("stm32-usb-l1", "test_usb_l1.cpp"),
):
    l1_test = add_doctest(
        program,
        [here / source],
        static_with_devices if program == "stm32-i2c-l1" else static,
        env=l1_env,
        register=l152re is not None
        and l152rb is not None
        and l152rc is not None
        and (
            program not in ("stm32-flash-l1", "stm32-spi-l1")
            or (l152rba is not None and l152rca is not None)
        ),
    )
    l1_test.private.include_dirs.append(private_dir)
    for _, target in l1_firmwares.values():
        if target is not None:
            l1_test.depends(target)

unregistered = add_doctest(
    "stm32-unregistered",
    [here / "test_unregistered.cpp"],
    static,
    env={**u575_env, **l1_env},
    register=u575 is not None and h573 is not None and l152re is not None,
)
unregistered.private.include_dirs.append(private_dir)
for _, target in (*firmwares.values(), *h573_firmwares.values(), *l1_firmwares.values()):
    if target is not None:
        unregistered.depends(target)

gpio_analog = add_doctest(
    "stm32-gpio-analog",
    [here / "test_gpio_analog.cpp"],
    static,
    env={**u575_env, **h573_env, **l1_env, **l4_env},
    register=all(desc is not None for desc in (u575, h573, l152re, l152rb, l476rc)),
)
gpio_analog.private.include_dirs.append(private_dir)
for _, target in (
    *firmwares.values(),
    *h573_firmwares.values(),
    *l1_firmwares.values(),
    *l4_firmwares.values(),
):
    if target is not None:
        gpio_analog.depends(target)

rcc_gate = add_doctest(
    "stm32-rcc-gate",
    [here / "test_rcc_gate.cpp"],
    static,
    env={**u575_env, **h573_env, **l1_env, **l4_env},
    register=all(desc is not None for desc in (u575, h573, l152re, l476rc)),
)
rcc_gate.private.include_dirs.append(private_dir)
for _, target in (
    *firmwares.values(),
    *h573_firmwares.values(),
    *l1_firmwares.values(),
    *l4_firmwares.values(),
):
    if target is not None:
        rcc_gate.depends(target)

thermal = add_doctest(
    "stm32-thermal",
    [here / "test_thermal.cpp"],
    static,
    env={**u575_env, **h573_env, **l1_env, **l4_env},
    register=all(desc is not None for desc in (u575, h573, l152re, l476rc)),
)
thermal.private.include_dirs.append(private_dir)
for _, target in (
    *firmwares.values(),
    *h573_firmwares.values(),
    *l1_firmwares.values(),
    *l4_firmwares.values(),
):
    if target is not None:
        thermal.depends(target)

flash_geometry = add_doctest(
    "stm32-flash-geometry",
    [here / "test_flash_geometry.cpp"],
    static,
    env={
        "POPCORN_U575_2M_DESC": str(u575_2m),
        "POPCORN_H5_1M_DESC": str(h5_1m),
        "POPCORN_FW_FLASH_LL": str(firmwares["flash_ll"][0]),
        "POPCORN_FW_H573_FLASH_LL": str(h573_firmwares["h573_flash_ll"][0]),
    },
    register=u575_2m is not None and h5_1m is not None,
)
flash_geometry.private.include_dirs.append(private_dir)
for target in (firmwares["flash_ll"][1], h573_firmwares["h573_flash_ll"][1]):
    if target is not None:
        flash_geometry.depends(target)

family_rows = add_doctest(
    "stm32-family-rows",
    [here / "test_family_rows.cpp"],
    static,
    env={
        "POPCORN_M33_DESC": str(project_dir / "tests" / "data" / "core" / "m33.json"),
        "POPCORN_U575_2M_DESC": str(u575_2m),
        "POPCORN_H573_DESC": str(h573),
        "POPCORN_L476RC_DESC": str(l476rc),
    },
    register=u575_2m is not None and h573 is not None and l476rc is not None,
)
family_rows.private.include_dirs.append(private_dir)

ppb_privilege = add_doctest(
    "stm32-ppb-privilege",
    [here / "test_ppb_privilege.cpp"],
    static,
    env={
        "POPCORN_U575_DESC": str(u575),
        "POPCORN_H573_DESC": str(h573),
        "POPCORN_H5_1M_DESC": str(h5_1m),
        "POPCORN_L476RC_DESC": str(l476rc),
        "POPCORN_L152RE_DESC": str(l152re),
    },
    register=all(desc is not None for desc in (u575, h573, h5_1m, l476rc, l152re)),
)
ppb_privilege.private.include_dirs.append(private_dir)

class_a_h573 = add_doctest(
    "stm32-class-a-h573",
    [here / "test_class_a_h573.cpp"],
    static,
    env=h573_env,
    register=h573 is not None,
)
class_a_h573.private.include_dirs.append(private_dir)
for _, target in h573_firmwares.values():
    if target is not None:
        class_a_h573.depends(target)

gpdma_h573 = add_doctest(
    "stm32-gpdma-h573",
    [here / "test_gpdma_h573.cpp"],
    static,
    env=h573_env,
    register=h573 is not None,
)
gpdma_h573.private.include_dirs.append(private_dir)
for _, target in h573_firmwares.values():
    if target is not None:
        gpdma_h573.depends(target)

adc_h573 = add_doctest(
    "stm32-adc-h573",
    [here / "test_adc_h573.cpp"],
    static,
    env=h573_env,
    register=h573 is not None,
)
adc_h573.private.include_dirs.append(private_dir)
for _, target in h573_firmwares.values():
    if target is not None:
        adc_h573.depends(target)

hash_h573 = add_doctest(
    "stm32-hash-h573",
    [here / "test_hash_h573.cpp"],
    static,
    env=h573_env,
    register=h573 is not None,
)
hash_h573.private.include_dirs.append(private_dir)
for _, target in h573_firmwares.values():
    if target is not None:
        hash_h573.depends(target)

usb_drd_h573 = [
    add_doctest(name, [here / source], static, env=h573_env, register=h573 is not None)
    for name, source in (
        ("stm32-usb-drd", "test_usb_drd.cpp"),
        ("stm32-usb-drd-device", "test_usb_drd_device.cpp"),
    )
]
for program in usb_drd_h573:
    program.private.include_dirs.append(private_dir)
    for _, target in h573_firmwares.values():
        if target is not None:
            program.depends(target)

tim_spi_h573 = add_doctest(
    "stm32-tim-spi-h573",
    [here / "test_tim_spi_h573.cpp"],
    static_with_devices,
    env=h573_env,
    register=h573 is not None,
)
tim_spi_h573.private.include_dirs.append(private_dir)
for _, target in h573_firmwares.values():
    if target is not None:
        tim_spi_h573.depends(target)

link_queues = add_doctest("stm32-link-queues", [here / "test_link_queues.cpp"], static)
link_queues.private.include_dirs.append(project_dir / "native" / "src" / "bind")

pty = add_doctest(
    "stm32-pty",
    [here / "test_pty.cpp", project_dir / "native" / "src" / "bind" / "pty.cpp"],
    static,
)
pty.private.include_dirs.append(project_dir / "native" / "src" / "bind")

if u575 is not None:
    bench_irq = project.Program(
        "bench-irq", project.default_environment, sources=[here / "bench_irq.cpp"]
    )
    for library in static:
        bench_irq.link(library)
    bench_irq.private.defines.extend(
        f'{variable}="{value}"' for variable, value in u575_env.items()
    )
    lto = int("-flto=2" in core_static.public.link_flags)
    bench_irq.private.defines.append(f'POPCORN_BENCH_BUILD="variant={VARIANT} lto={lto}"')
    alias_bare_name(bench_irq)
    for _, target in firmwares.values():
        if target is not None:
            bench_irq.depends(target)

uart_wire = add_doctest(
    "stm32-uart-wire",
    [here / "test_uart_wire.cpp"],
    static,
    env=u575_env,
    register=u575 is not None,
)
uart_wire.private.include_dirs.append(private_dir)
for _, target in firmwares.values():
    if target is not None:
        uart_wire.depends(target)

system_uart = add_doctest(
    "stm32-system",
    [here / "test_system_uart.cpp"],
    static,
    env=u575_env,
    register=u575 is not None,
)
system_uart.private.include_dirs.append(private_dir)
for _, target in firmwares.values():
    if target is not None:
        system_uart.depends(target)

spi_medium = add_doctest(
    "stm32-spi-medium",
    [here / "test_spi_medium.cpp"],
    static,
    env=u575_env,
    register=u575 is not None,
)
spi_medium.private.include_dirs.append(private_dir)
for _, target in firmwares.values():
    if target is not None:
        spi_medium.depends(target)

i2c_medium = add_doctest(
    "stm32-i2c-medium",
    [here / "test_i2c_medium.cpp"],
    static_with_devices,
    env=u575_env,
    register=u575 is not None,
)
i2c_medium.private.include_dirs.append(private_dir)
for _, target in firmwares.values():
    if target is not None:
        i2c_medium.depends(target)

if u575 is not None:
    bench_system = project.Program(
        "bench-system", project.default_environment, sources=[here / "bench_system.cpp"]
    )
    for library in shared:
        bench_system.link(library)
    bench_system.private.defines.extend(
        f'{variable}="{value}"' for variable, value in u575_env.items()
    )
    lto = int("-flto=2" in core_static.public.link_flags)
    bench_system.private.defines.append(f'POPCORN_BENCH_BUILD="variant={VARIANT} lto={lto}"')
    alias_bare_name(bench_system)
    for _, target in firmwares.values():
        if target is not None:
            bench_system.depends(target)
