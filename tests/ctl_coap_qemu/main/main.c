#include "sdkconfig.h"
#include "espb_manager.h"
#include "espb_ctl_coap.h"

#include "esp_eth.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "nvs_flash.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"

#include <string.h>

static const char *TAG = "ctl_coap_demo";
static EventGroupHandle_t s_net_eg;
static const EventBits_t BIT_GOT_IP = BIT0;

static EspbManager s_mgr;
static EspbCtlCoapServer s_coap;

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
    ESP_ERROR_CHECK(esp_netif_attach(eth_netif, esp_eth_new_netif_glue(eth)));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_GOT_IP, on_ip_event, NULL));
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

    EspbMgrConfig mcfg;
    memset(&mcfg, 0, sizeof(mcfg));
    mcfg.src_partition_label = "espb_src";
    mcfg.aot_partition_label = "espb_aot";
    EspbResult res = espb_mgr_init(&s_mgr, &mcfg);
    if (res != ESPB_OK) {
        ESP_LOGE(TAG, "espb_mgr_init failed: %d", (int)res);
        return;
    }

    EspbCtlCoapConfig ccfg;
    memset(&ccfg, 0, sizeof(ccfg));
    ccfg.mgr = &s_mgr;
    ccfg.port = CONFIG_ESPB_CTL_COAP_PORT;
    ccfg.uri_path = CONFIG_ESPB_CTL_COAP_URI_PATH;
#ifdef CONFIG_ESPB_DEMO_ALLOW_UNAUTH_CTL
    ccfg.allow_unauthenticated = true;
#endif
    res = espb_ctl_coap_start(&s_coap, &ccfg);
    if (res != ESPB_OK) {
        ESP_LOGE(TAG, "espb_ctl_coap_start failed: %d", (int)res);
        return;
    }
    ESP_LOGI(TAG, "ESPB_COAP_READY port=%d path=/%s",
             CONFIG_ESPB_CTL_COAP_PORT, CONFIG_ESPB_CTL_COAP_URI_PATH);
}
