set(ESPB_MGR_SRCS "")
if(CONFIG_ESPB_ENABLE_BLOB_STORE OR CONFIG_ESPB_ENABLE_AOT)
    list(APPEND ESPB_MGR_SRCS "src/espb_manager.c" "src/espb_contract.c" "src/espb_contract_host.c")
    if(CONFIG_ESPB_MGR_ENABLE_CTL)
        list(APPEND ESPB_MGR_SRCS "src/espb_mgr_ctl.c")
    endif()
endif()

idf_component_register(
    SRCS ${ESPB_MGR_SRCS}
    INCLUDE_DIRS "include"
    REQUIRES "espb" "esp_partition" "freertos" "esp_timer" "log"
)

if(CONFIG_ESPB_ENABLE_BLOB_STORE OR CONFIG_ESPB_ENABLE_AOT)
    target_compile_options(${COMPONENT_LIB} PRIVATE $<$<COMPILE_LANGUAGE:C>:-std=gnu99>)
endif()
