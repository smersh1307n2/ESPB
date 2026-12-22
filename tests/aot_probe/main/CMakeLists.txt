if(CONFIG_IDF_TARGET_ESP32)
    set(AOT_STUB_SRC "aot_stub_xtensa.S")
elseif(CONFIG_IDF_TARGET_ESP32C3)
    set(AOT_STUB_SRC "aot_stub_riscv.S")
else()
    message(FATAL_ERROR "Unsupported target for espb_aot_probe")
endif()

idf_component_register(
    SRCS "probe_main.c" "${AOT_STUB_SRC}"
    INCLUDE_DIRS "."
    REQUIRES esp_partition spi_flash soc esp_mm esp_system heap esp_rom
)
