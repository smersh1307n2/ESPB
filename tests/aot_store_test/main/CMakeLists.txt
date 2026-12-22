if(IDF_TARGET STREQUAL "esp32")
    set(STUB_SRC "aot_xip_call_xtensa.S")
elseif(IDF_TARGET STREQUAL "esp32c3")
    set(STUB_SRC "aot_xip_call_riscv.S")
else()
    message(FATAL_ERROR "Unsupported IDF_TARGET for espb_aot_store_test: ${IDF_TARGET}")
endif()

idf_component_register(
    SRCS "store_test_main.c" "${STUB_SRC}"
    INCLUDE_DIRS "."
    REQUIRES espb esp_partition esp_rom soc heap spi_flash
)
