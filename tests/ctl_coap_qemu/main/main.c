#include "sdkconfig.h"
#include "espb_api.h"
#include "espb_aot.h"
#include "espb_callback_system.h"
#include "espb_contract_host.h"
#include "espb_host_symbols.h"
#include "espb_manager.h"
#include "espb_ctl_coap.h"
#include "esp_eth.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "nvs_flash.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern void iram_pool_init_wrapper(void);

static const char *TAG = "ctl_coap_demo";
static EventGroupHandle_t s_net_eg;
static const EventBits_t BIT_GOT_IP = BIT0;
static EspbManager s_mgr;
static EspbCtlCoapServer s_coap;
static volatile bool s_reboot_pending = false;
#ifdef CONFIG_ETH_USE_OPENETH
static esp_eth_handle_t s_eth = NULL;
static esp_eth_netif_glue_handle_t s_eth_glue = NULL;
static esp_netif_t *s_eth_netif = NULL;
#endif

static void on_ip_event(void *arg, esp_event_base_t base, int32_t id, void *data) {
    (void)arg; (void)base;
    if (id == IP_EVENT_ETH_GOT_IP || id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *ev = (const ip_event_got_ip_t *)data;
        ESP_LOGI(TAG, "Got IP: " IPSTR, IP2STR(&ev->ip_info.ip));
        xEventGroupSetBits(s_net_eg, BIT_GOT_IP);
    }
}

#ifdef CONFIG_ETH_USE_OPENETH
static void start_network_openeth(void) {
    esp_netif_config_t netif_cfg = ESP_NETIF_DEFAULT_ETH();
    esp_netif_t *eth_netif = esp_netif_new(&netif_cfg);

    eth_mac_config_t mac_cfg = ETH_MAC_DEFAULT_CONFIG();
    esp_eth_mac_t *mac = esp_eth_mac_new_openeth(&mac_cfg);

    eth_phy_config_t phy_cfg = ETH_PHY_DEFAULT_CONFIG();
    phy_cfg.phy_addr = 1; /* QEMU openeth emulates DP83848C PHY at addr 1 (same as ZtLiteESP) */
    esp_eth_phy_t *phy = esp_eth_phy_new_generic(&phy_cfg);

    esp_eth_handle_t eth = NULL;
    esp_eth_config_t cfg = ETH_DEFAULT_CONFIG(mac, phy);
    ESP_ERROR_CHECK(esp_eth_driver_install(&cfg, &eth));
    s_eth_netif = eth_netif;
    s_eth_glue = esp_eth_new_netif_glue(eth);
    ESP_ERROR_CHECK(esp_netif_attach(eth_netif, s_eth_glue));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_GOT_IP, on_ip_event, NULL));
    s_eth = eth;
    ESP_ERROR_CHECK(esp_eth_start(eth));
    ESP_LOGI(TAG, "OpenETH started (QEMU mode)");
}
#else
static void on_wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data) {
    (void)arg; (void)base; (void)data;
    if (id == WIFI_EVENT_STA_START || id == WIFI_EVENT_STA_DISCONNECTED) {
        esp_wifi_connect();
    }
}

static void start_network_wifi(void) {
    esp_netif_create_default_wifi_sta();
    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init_cfg));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_wifi_event, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_ip_event, NULL));

    wifi_config_t wcfg;
    memset(&wcfg, 0, sizeof(wcfg));
    strncpy((char *)wcfg.sta.ssid, CONFIG_ESPB_DEMO_WIFI_SSID, sizeof(wcfg.sta.ssid) - 1u);
    strncpy((char *)wcfg.sta.password, CONFIG_ESPB_DEMO_WIFI_PASSWORD, sizeof(wcfg.sta.password) - 1u);
    wcfg.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wcfg));
    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_LOGI(TAG, "WiFi STA started for SSID '%s'", CONFIG_ESPB_DEMO_WIFI_SSID);
}
#endif

#if defined(CONFIG_ESPB_DEMO_LAB_AUTH_POLICY) && CONFIG_ESPB_DEMO_LAB_AUTH_POLICY && \
    defined(CONFIG_ETH_USE_OPENETH) && CONFIG_ETH_USE_OPENETH
static bool demo_lab_auth_cb(void *ctx, uint8_t cmd, uint32_t module_id) {
    (void)ctx;
    (void)cmd;
    /* Deny explicit test sentinel module ID to exercise fail-closed auth over CoAP. */
    if (module_id == 0xDEAD0001u) {
        return false;
    }
    return true;
}
#endif

static void reboot_task(void *arg) {
    (void)arg;
    /* Wait briefly so coap_server_task transmits the piggybacked ACK over UDP first. */
    vTaskDelay(pdMS_TO_TICKS(150));
    ESP_LOGI(TAG, "Executing software reboot (esp_restart)...");
    espb_ctl_coap_stop(&s_coap);
    espb_mgr_deinit(&s_mgr);
#ifdef CONFIG_ETH_USE_OPENETH
    if (s_eth) {
        (void)esp_eth_stop(s_eth);
        if (s_eth_glue) {
            (void)esp_eth_del_netif_glue(s_eth_glue);
            s_eth_glue = NULL;
        }
        (void)esp_eth_driver_uninstall(s_eth);
        s_eth = NULL;
        if (s_eth_netif) {
            esp_netif_destroy(s_eth_netif);
            s_eth_netif = NULL;
        }
    }
#else
    (void)esp_wifi_stop();
#endif
    esp_restart();
}

static void on_ctl_reboot(void *ctx) {
    (void)ctx;
    if (s_reboot_pending) {
        return;
    }
    s_reboot_pending = true;
    (void)xTaskCreate(reboot_task, "espb_reboot", 4096u, NULL, tskIDLE_PRIORITY + 4u, NULL);
}

void app_main(void) {
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    s_net_eg = xEventGroupCreate();
#ifdef CONFIG_ETH_USE_OPENETH
    start_network_openeth();
#else
    start_network_wifi();
#endif

    xEventGroupWaitBits(s_net_eg, BIT_GOT_IP, pdFALSE, pdTRUE, portMAX_DELAY);

    /* Core ESPB runtime initialization (shared by INTERP / JIT / AOT + Contract API). */
    iram_pool_init_wrapper();
    ESP_ERROR_CHECK(espb_callback_system_init() == ESPB_OK ? ESP_OK : ESP_FAIL);
    static const EspbSymbol s_demo_named_symbols[] = {
        { "printf", (const void *)&printf },
        { "puts", (const void *)&puts },
        { "putchar", (const void *)&putchar },
        { "strcmp", (const void *)&strcmp },
        { "strcpy", (const void *)&strcpy },
        { "memcmp", (const void *)&memcmp },
        { "memcpy", (const void *)&memcpy },
        { "memset", (const void *)&memset },
        { "malloc", (const void *)&malloc },
        { "free", (const void *)&free },
        { "vTaskDelay", (const void *)&vTaskDelay },
        { "vTaskDelete", (const void *)&vTaskDelete },
        { "xTaskCreate", (const void *)&xTaskCreate },
        { "xTaskCreatePinnedToCore", (const void *)&xTaskCreatePinnedToCore },
        ESP_ELFSYM_END
    };
    init_cpp_symbols();
    espb_register_symbol_table(0, s_demo_named_symbols);
#if defined(CONFIG_ESPB_ENABLE_AOT) && CONFIG_ESPB_ENABLE_AOT
    if (espb_aot_got_init() != ESPB_OK) {
        ESP_LOGE(TAG, "espb_aot_got_init failed");
        return;
    }
#endif

    EspbMgrConfig mcfg = espb_mgr_default_config();
    mcfg.src_partition_label = "espb_src";
    mcfg.aot_partition_label = "espb_aot";
#if defined(CONFIG_ESPB_ENABLE_AOT) && CONFIG_ESPB_ENABLE_AOT
    mcfg.enable_aot_store = true;
#endif
    EspbResult res = espb_mgr_init(&s_mgr, &mcfg);
    if (res != ESPB_OK) {
        ESP_LOGE(TAG, "espb_mgr_init failed: %d", (int)res);
        return;
    }
    espb_contract_host_bind_manager(&s_mgr);
    espb_contract_host_register_symbols(ESPB_CONTRACT_HOST_MODULE_NUM);

    /* Run any persisted AUTO_START modules (reusing AOT XIP cache across reboots). */
    uint32_t boot_executed = 0u;
    const EspbResult seq_res = espb_mgr_run_sequence(&s_mgr, &boot_executed);
    ESP_LOGI(TAG, "ESPB_BOOT_AUTOSTART res=%d executed=%lu active=%lu",
             (int)seq_res, (unsigned long)boot_executed,
             (unsigned long)espb_mgr_get_active_count(&s_mgr));

    EspbCtlCoapConfig ccfg;
    memset(&ccfg, 0, sizeof(ccfg));
    ccfg.mgr = &s_mgr;
    ccfg.port = CONFIG_ESPB_CTL_COAP_PORT;
    ccfg.uri_path = CONFIG_ESPB_CTL_COAP_URI_PATH;
    ccfg.reboot = on_ctl_reboot;
#if defined(CONFIG_ESPB_DEMO_LAB_AUTH_POLICY) && CONFIG_ESPB_DEMO_LAB_AUTH_POLICY && \
    defined(CONFIG_ETH_USE_OPENETH) && CONFIG_ETH_USE_OPENETH
    ccfg.auth = demo_lab_auth_cb;
    ccfg.allow_unauthenticated = false;
#elif defined(CONFIG_ESPB_DEMO_ALLOW_UNAUTH_CTL) && CONFIG_ESPB_DEMO_ALLOW_UNAUTH_CTL && \
      defined(CONFIG_ETH_USE_OPENETH) && CONFIG_ETH_USE_OPENETH
    ccfg.allow_unauthenticated = true;
#else
    /* Fail-closed default: mutating commands return UNAUTHORIZED without an auth callback. */
    ccfg.auth = NULL;
    ccfg.allow_unauthenticated = false;
#endif

    res = espb_ctl_coap_start(&s_coap, &ccfg);
    if (res != ESPB_OK) {
        ESP_LOGE(TAG, "espb_ctl_coap_start failed: %d", (int)res);
        return;
    }
    ESP_LOGI(TAG, "ESPB_COAP_READY port=%d path=/%s",
             CONFIG_ESPB_CTL_COAP_PORT, CONFIG_ESPB_CTL_COAP_URI_PATH);
}
