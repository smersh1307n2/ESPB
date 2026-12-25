set(ESPB_COAP_SRCS "")
if(CONFIG_ESPB_CTL_COAP_ENABLE)
    list(APPEND ESPB_COAP_SRCS "src/espb_coap_codec.c" "src/espb_ctl_coap.c")
endif()

idf_component_register(
    SRCS ${ESPB_COAP_SRCS}
    INCLUDE_DIRS "include"
    REQUIRES "espb_manager" "lwip" "freertos" "log"
)

if(CONFIG_ESPB_CTL_COAP_ENABLE)
    target_compile_options(${COMPONENT_LIB} PRIVATE $<$<COMPILE_LANGUAGE:C>:-std=gnu99>)
endif()
