#include <stdint.h>
#define ESPB_CONTRACT_EXPORT __attribute__((used, noinline))
#define CONTRACT_PROVIDER_ID 0x2101u

extern int32_t espb_c_set_version(uint32_t module_id, uint32_t abi_version);
extern int32_t espb_c_export_fn(uint32_t module_id, uint32_t method_id,
                                const char *name, const char *export_name);
extern int32_t espb_c_add_cb_slot(uint32_t module_id, uint32_t method_id,
                                  const char *name);

/* The manager invokes function zero as the module entry point. Keep app_main first. */
ESPB_CONTRACT_EXPORT int32_t app_main(void) {
    if (espb_c_set_version(CONTRACT_PROVIDER_ID, 1u) != 0) return -1;
    if (espb_c_export_fn(CONTRACT_PROVIDER_ID, 1u, "add", "contract_add") != 0) return -2;
    if (espb_c_add_cb_slot(CONTRACT_PROVIDER_ID, 3u, "on_event") != 0) return -3;
    return 0;
}

ESPB_CONTRACT_EXPORT int32_t contract_add(int32_t a, int32_t b) {
    return a + b;
}
