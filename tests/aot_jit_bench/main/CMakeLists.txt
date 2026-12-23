set(ESPB_AOT_FETCH_PROBE_SRC "")
if(IDF_TARGET STREQUAL "esp32")
    set(ESPB_AOT_FETCH_PROBE_SRC "aot_fetch_probe_xtensa.S")
endif()

idf_component_register(SRCS "aot_jit_bench.cpp" "${ESPB_AOT_FETCH_PROBE_SRC}"
                       INCLUDE_DIRS "."
                       REQUIRES espb esp_partition spi_flash app_update)
