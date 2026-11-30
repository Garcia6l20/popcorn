from pathlib import Path

here = Path(__file__).resolve().parent
framework = [
    here / name
    for name in ("bus.cpp", "lines.cpp", "register_file.cpp", "register_layer.cpp", "registry.cpp")
]
stm32 = [
    here / "stm32" / name
    for name in (
        "models.cpp",
        "rcc.cpp",
        "caches.cpp",
        "pwr.cpp",
        "flash.cpp",
        "flash_l1.cpp",
        "gpio.cpp",
        "exti_u5h5.cpp",
        "exti_l1l4.cpp",
        "gpdma.cpp",
        "dma_l1l4.cpp",
        "usart.cpp",
        "uart_wire.cpp",
        "tim.cpp",
        "iwdg.cpp",
        "wwdg.cpp",
        "lpgpio.cpp",
        "lptim_l4.cpp",
        "lptim_u5h5.cpp",
        "rtc_u5h5.cpp",
        "rtc_l1l4.cpp",
        "spi_u5h5.cpp",
        "spi_medium.cpp",
        "spi_l1l4.cpp",
        "i2c.cpp",
        "i2c_medium.cpp",
        "i2c_l1.cpp",
        "sai.cpp",
        "mdf.cpp",
        "otg_fs.cpp",
        "usb_drd.cpp",
        "adc.cpp",
        "adc4.cpp",
        "adc_l1.cpp",
        "dbgmcu.cpp",
        "crc.cpp",
        "dac.cpp",
        "crs.cpp",
        "hash.cpp",
        "rng.cpp",
        "gtzc.cpp",
        "syscfg_u5.cpp",
        "syscfg_l1l4.cpp",
        "sbs.cpp",
        "vrefbuf.cpp",
        "board_analog.cpp",
        "dts.cpp",
        "cordic.cpp",
        "dma2d.cpp",
        "fmac.cpp",
        "ramcfg.cpp",
    )
]
stm32_entry = here / "stm32" / "plugin.cpp"
usb = [here / "usb" / name for name in ("host.cpp", "cdc_acm.cpp", "hid.cpp", "uac2.cpp")]
devices = [here / "devices" / name for name in ("at25sf.cpp", "i2c_eeprom.cpp", "i2c_table.cpp")]
devices_extension = [here / "devices" / "bind.cpp"]
