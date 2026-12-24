idf_component_register(
    SRCS "e2e_main.c"
    INCLUDE_DIRS "."
    EMBED_FILES
        "../../../modules/qemu_seed/11_fibonacci.jit.espb"
        "../../../modules/qemu_seed/test_04_calls_calls.espb"
        "../../../modules/qemu_seed/13_all_tests.jit.espb"
        "../bytecode/contract_provider.jit.espb"
        "../bytecode/contract_consumer.jit.espb"
    REQUIRES espb espb_manager esp_partition esp_rom soc heap spi_flash esp_system esp_timer spiffs
)
