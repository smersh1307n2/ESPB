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
#include "esp_cpu.h"
#include "esp_rom_sys.h"
#include "freertos/timers.h"
#include <math.h>
#include "esp_wifi.h"
#include "nvs_flash.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern void iram_pool_init_wrapper(void);

static const char *TAG = "ctl_coap_demo";
static EventGroupHandle_t s_net_eg;
static const EventBits_t BIT_GOT_IP = BIT0;
static EspbManager s_mgr;
static EspbCtlCoapServer s_coap;

typedef void (*host_cb1_t)(void *);
typedef void (*host_cb2_t)(int, void *);

__attribute__((noinline, optimize("O0")))
void host_invoke_cb(host_cb1_t cb, void *data) {
    if (cb) cb(data);
}

__attribute__((noinline, optimize("O0")))
void host_invoke_cb2(host_cb2_t cb, int value, void *data) {
    if (cb) cb(value, data);
}

void native_set_magic_number(int *out) {
    if (out) *out = 42;
}

static uint32_t host_esp_cpu_get_cycle_count(void) { return esp_cpu_get_cycle_count(); }

static void my_custom_print(const char *message) {
    printf("ESPB module: %s\n", message ? message : "(null)");
}

static portMUX_TYPE demo_atomic_mux = portMUX_INITIALIZER_UNLOCKED;

static uint64_t demo_atomic_exchange_8(volatile void *address, uint64_t value, int memory_order) {
    (void)memory_order;
    volatile uint64_t *target = (volatile uint64_t *)address;
    taskENTER_CRITICAL(&demo_atomic_mux);
    const uint64_t old = *target;
    *target = value;
    taskEXIT_CRITICAL(&demo_atomic_mux);
    return old;
}

static uint32_t demo_atomic_fetch_add_4(volatile void *address, uint32_t value, int memory_order) {
    (void)memory_order;
    volatile uint32_t *target = (volatile uint32_t *)address;
    taskENTER_CRITICAL(&demo_atomic_mux);
    const uint32_t old = *target;
    *target = old + value;
    taskEXIT_CRITICAL(&demo_atomic_mux);
    return old;
}

static uint32_t demo_atomic_exchange_4(volatile void *address, uint32_t value, int memory_order) {
    (void)memory_order;
    volatile uint32_t *target = (volatile uint32_t *)address;
    taskENTER_CRITICAL(&demo_atomic_mux);
    const uint32_t old = *target;
    *target = value;
    taskEXIT_CRITICAL(&demo_atomic_mux);
    return old;
}

static bool demo_atomic_compare_exchange_4(volatile void *address, void *expected,
                                           uint32_t desired, bool weak,
                                           int success_order, int failure_order) {
    (void)weak;
    (void)success_order;
    (void)failure_order;
    volatile uint32_t *target = (volatile uint32_t *)address;
    uint32_t *expected_value = (uint32_t *)expected;
    taskENTER_CRITICAL(&demo_atomic_mux);
    const bool exchanged = (*target == *expected_value);
    if (exchanged) *target = desired;
    else *expected_value = *target;
    taskEXIT_CRITICAL(&demo_atomic_mux);
    return exchanged;
}

static TimerHandle_t demo_xTimerCreate(const char *name, TickType_t period,
                                       UBaseType_t reload, void *id,
                                       TimerCallbackFunction_t cb) {
    if (period == 0) period = 1;
    return xTimerCreate(name, period, reload, id, cb);
}

static const EspbSymbolFast s_demo_fast_symbols[] = {
#include "symbols/custom_fast.sym"
};

static const EspbSymbol s_demo_named_symbols[] = {
    {"printf", (const void *)&printf},
    {"puts", (const void *)&puts},
    {"putchar", (const void *)&putchar},
    {"strcmp", (const void *)&strcmp},
    {"memcmp", (const void *)&memcmp},
    {"sqrtf", (const void *)&sqrtf},
    {"sqrt", (const void *)&sqrt},
    {"__atomic_fetch_add_4", (const void *)&demo_atomic_fetch_add_4},
    {"__atomic_exchange_4", (const void *)&demo_atomic_exchange_4},
    {"__atomic_compare_exchange_4", (const void *)&demo_atomic_compare_exchange_4},
    {"esp_cpu_get_cycle_count", (const void *)&host_esp_cpu_get_cycle_count},
    {"esp_rom_get_cpu_ticks_per_us", (const void *)&esp_rom_get_cpu_ticks_per_us},
    {"host_invoke_cb", (const void *)&host_invoke_cb},
    {"host_invoke_cb2", (const void *)&host_invoke_cb2},
    {"set_magic_number", (const void *)&native_set_magic_number},
    {"my_custom_print", (const void *)&my_custom_print},
    {"__atomic_exchange_8", (const void *)&demo_atomic_exchange_8},
    {"vTaskDelay", (const void *)&vTaskDelay},
    {"xTaskCreatePinnedToCore", (const void *)&xTaskCreatePinnedToCore},
    {"vTaskDelete", (const void *)&vTaskDelete},
    {"xTaskGetTickCount", (const void *)&xTaskGetTickCount},
    {"xTimerCreate", (const void *)&demo_xTimerCreate},
    {"xTimerGenericCommand", (const void *)&xTimerGenericCommand},
    {"pvTimerGetTimerID", (const void *)&pvTimerGetTimerID},
    ESP_ELFSYM_END
};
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
    esp_eth_phy_t *phy = esp_eth_phy_new_dp83848(&phy_cfg);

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

typedef struct {
    SemaphoreHandle_t wake_sem;
    SemaphoreHandle_t done_sem;
    int32_t worker_tok;
    volatile int32_t stop_cb_calls;
    volatile int32_t stop_cb_reason;
    volatile int32_t worker_saw_stop;
    volatile uint32_t worker_stop_reason;
} DemoWorkerDrainCtx;

static DemoWorkerDrainCtx s_drain_ctx;

static EspbResult on_drain_stop_cb(void *ctx, const Value *args, uint32_t num_args, Value *out_res) {
    (void)out_res;
    DemoWorkerDrainCtx *d = (DemoWorkerDrainCtx *)ctx;
    d->stop_cb_calls++;
    if (num_args > 0u && args) {
        d->stop_cb_reason = args[0].i32;
    }
    if (d->wake_sem) {
        xSemaphoreGive(d->wake_sem);
    }
    return ESPB_OK;
}

static void drain_worker_task(void *arg) {
    DemoWorkerDrainCtx *d = (DemoWorkerDrainCtx *)arg;
    (void)xSemaphoreTake(d->wake_sem, pdMS_TO_TICKS(5000));
    d->worker_saw_stop = espb_c_worker_should_stop(d->worker_tok);
    d->worker_stop_reason = espb_c_worker_stop_reason(d->worker_tok);
    /* Sleep briefly so espb_mgr_stop_module_ex must unlock and poll across ticks. */
    vTaskDelay(pdMS_TO_TICKS(40));
    espb_c_worker_leave(d->worker_tok);
    xSemaphoreGive(d->done_sem);
    vTaskDelete(NULL);
}

static void run_boot2_worker_drain_selftest(uint32_t target_id) {
    memset(&s_drain_ctx, 0, sizeof(s_drain_ctx));
    s_drain_ctx.wake_sem = xSemaphoreCreateBinary();
    s_drain_ctx.done_sem = xSemaphoreCreateBinary();
    if (!s_drain_ctx.wake_sem || !s_drain_ctx.done_sem) {
        ESP_LOGE(TAG, "ESPB_WORKER_DRAIN_E2E=FAIL reason=sem_alloc");
        goto cleanup;
    }
    if (espb_mgr_contract_add_cb_slot(&s_mgr, target_id, ESPB_CONTRACT_SLOT_STOP, "on_stop") != ESPB_OK) {
        ESP_LOGE(TAG, "ESPB_WORKER_DRAIN_E2E=FAIL reason=add_slot");
        goto cleanup;
    }
    EspbContractSubHandle sub;
    if (espb_mgr_contract_subscribe_native(
            &s_mgr, ESPB_CONTRACT_HOST_ID, target_id, ESPB_CONTRACT_SLOT_STOP,
            on_drain_stop_cb, &s_drain_ctx, &sub) != ESPB_OK) {
        ESP_LOGE(TAG, "ESPB_WORKER_DRAIN_E2E=FAIL reason=subscribe");
        goto cleanup;
    }
    s_drain_ctx.worker_tok = espb_c_worker_enter(target_id);
    if (s_drain_ctx.worker_tok <= 0) {
        ESP_LOGE(TAG, "ESPB_WORKER_DRAIN_E2E=FAIL reason=worker_enter");
        goto cleanup;
    }
    if (xTaskCreate(drain_worker_task, "espb_drain_tst", 3072u, &s_drain_ctx,
                    tskIDLE_PRIORITY + 3u, NULL) != pdPASS) {
        espb_c_worker_leave(s_drain_ctx.worker_tok);
        ESP_LOGE(TAG, "ESPB_WORKER_DRAIN_E2E=FAIL reason=task_create");
        goto cleanup;
    }
    const EspbResult sr = espb_mgr_stop_module_ex(&s_mgr, target_id, 0u);
    const BaseType_t done_ok = xSemaphoreTake(s_drain_ctx.done_sem, pdMS_TO_TICKS(2000));
    const uint32_t active_after_stop = espb_mgr_get_active_count(&s_mgr);
    if (sr != ESPB_OK || done_ok != pdTRUE || active_after_stop != 1u ||
        s_drain_ctx.stop_cb_calls != 1 ||
        s_drain_ctx.stop_cb_reason != (int32_t)ESPB_MGR_STOP_REASON_STOP ||
        s_drain_ctx.worker_saw_stop != 1 ||
        s_drain_ctx.worker_stop_reason != (uint32_t)ESPB_MGR_STOP_REASON_STOP) {
        ESP_LOGE(TAG, "ESPB_WORKER_DRAIN_E2E=FAIL sr=%d done=%d active=%lu cb=%ld/%ld worker=%ld/%lu",
                 (int)sr, (int)done_ok, (unsigned long)active_after_stop,
                 (long)s_drain_ctx.stop_cb_calls, (long)s_drain_ctx.stop_cb_reason,
                 (long)s_drain_ctx.worker_saw_stop, (unsigned long)s_drain_ctx.worker_stop_reason);
        goto cleanup;
    }
    Value rr = {0};
    const EspbResult run_res = espb_mgr_run_module(&s_mgr, target_id, NULL, 0u, &rr);
    if (run_res != ESPB_OK || rr.i32 != 119 || espb_mgr_get_active_count(&s_mgr) != 2u) {
        ESP_LOGE(TAG, "ESPB_WORKER_DRAIN_E2E=FAIL restart_res=%d ret=%ld active=%lu",
                 (int)run_res, (long)rr.i32, (unsigned long)espb_mgr_get_active_count(&s_mgr));
        goto cleanup;
    }
    ESP_LOGI(TAG, "ESPB_WORKER_DRAIN_E2E=PASS target=0x%08lx reason=%lu",
             (unsigned long)target_id, (unsigned long)s_drain_ctx.worker_stop_reason);
cleanup:
    if (s_drain_ctx.wake_sem) { vSemaphoreDelete(s_drain_ctx.wake_sem); s_drain_ctx.wake_sem = NULL; }
    if (s_drain_ctx.done_sem) { vSemaphoreDelete(s_drain_ctx.done_sem); s_drain_ctx.done_sem = NULL; }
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

static bool on_ctl_reboot(void *ctx) {
    (void)ctx;
    if (s_reboot_pending) {
        return false;
    }
    s_reboot_pending = true;
    const BaseType_t created = xTaskCreate(
        reboot_task, "espb_reboot", 4096u, NULL, tskIDLE_PRIORITY + 4u, NULL);
    if (created != pdPASS) {
        s_reboot_pending = false;
        ESP_LOGE(TAG, "Failed to create reboot task; reboot command rejected");
        return false;
    }
    return true;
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
    init_cpp_symbols();
    espb_register_custom_index_symbol_table(s_demo_fast_symbols);
    espb_register_symbol_table(0, s_demo_named_symbols);
#if defined(CONFIG_ESPB_ENABLE_AOT) && CONFIG_ESPB_ENABLE_AOT
    if (espb_aot_got_init() != ESPB_OK) {
        ESP_LOGE(TAG, "espb_aot_got_init failed");
        return;
    }
#endif

    EspbMgrConfig mcfg = espb_mgr_default_config();
    mcfg.auto_create_task = true; /* Exercise the idle worker and its shutdown in QEMU regression. */
    mcfg.src_partition_label = "espb_test_src";
    mcfg.aot_partition_label = "espb_test_aot";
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
#if defined(CONFIG_ESPB_DEMO_LAB_AUTH_POLICY) && CONFIG_ESPB_DEMO_LAB_AUTH_POLICY && \
    defined(CONFIG_ETH_USE_OPENETH) && CONFIG_ETH_USE_OPENETH
    if (seq_res == ESPB_OK && boot_executed == 2u && espb_mgr_get_active_count(&s_mgr) == 2u) {
        run_boot2_worker_drain_selftest(0x2102u);
    }
#endif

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
