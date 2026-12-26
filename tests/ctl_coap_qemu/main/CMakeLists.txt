idf_component_register(
    SRCS "main.c"
    INCLUDE_DIRS "." "${CMAKE_CURRENT_LIST_DIR}/../../../main"
    REQUIRES "espb" "espb_manager" "espb_ctl_coap"
             "esp_eth" "esp_wifi" "esp_netif" "esp_event"
             "nvs_flash" "freertos" "log" "esp_timer" "esp_system" "esp_hw_support")
