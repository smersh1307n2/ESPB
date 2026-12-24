#include <stdint.h>
#define ESPB_CONTRACT_EXPORT __attribute__((used, noinline))
#define CONTRACT_PROVIDER_ID 0x2101u
#define CONTRACT_CONSUMER_ID 0x2102u

extern int32_t espb_c_bind(uint32_t owner_id, uint32_t provider_id,
                           uint32_t min_abi, uint32_t method_id);
extern void espb_c_unbind(int32_t handle_id);
extern int32_t espb_c_call_i32(int32_t handle_id, int32_t argc,
                               int32_t a0, int32_t a1, int32_t a2, int32_t *out_i32);
extern int32_t espb_c_subscribe(uint32_t subscriber_id, uint32_t provider_id,
                                uint32_t slot_method_id, const char *export_name);
extern void espb_c_unsubscribe(int32_t sub_id);
extern int32_t espb_c_emit_i32(uint32_t provider_id, uint32_t slot_method_id,
                               int32_t argc, int32_t a0, int32_t a1, int32_t a2);

static volatile int32_t s_callback_value;

/* The manager invokes function zero as the module entry point. Keep app_main first. */
ESPB_CONTRACT_EXPORT int32_t app_main(void) {
    s_callback_value = 0;
    const int32_t handle = espb_c_bind(CONTRACT_CONSUMER_ID, CONTRACT_PROVIDER_ID, 1u, 1u);
    if (handle < 0) return -10;
    const int32_t sub = espb_c_subscribe(CONTRACT_CONSUMER_ID, CONTRACT_PROVIDER_ID,
                                         3u, "consumer_on_event");
    if (sub < 0) { espb_c_unbind(handle); return -11; }
    int32_t sum = 0;
    const int32_t call_rc = espb_c_call_i32(handle, 2, 19, 23, 0, &sum);
    const int32_t emit_rc = espb_c_emit_i32(CONTRACT_PROVIDER_ID, 3u, 1, 77, 0, 0);
    espb_c_unsubscribe(sub);
    espb_c_unbind(handle);
    if (call_rc != 0) return -12;
    if (sum != 42) return -13;
    if (emit_rc != 0) return -14;
    if (s_callback_value != 77) return -15;
    return 42 + s_callback_value;
}

ESPB_CONTRACT_EXPORT int32_t consumer_on_event(int32_t value) {
    s_callback_value = value;
    return 0;
}
