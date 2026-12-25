#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
OUT="$(mktemp -d)"
trap 'rm -rf "$OUT"' EXIT

INC=(
  -I"$ROOT/tests/host_c/stubs"
  -I"$ROOT/components/espb/include"
  -I"$ROOT/components/espb_manager/include"
)
CFLAGS=(-std=gnu99 -O2 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-omit-frame-pointer)

# 1. Heap manager (Release & Debug)
gcc "${CFLAGS[@]}" "${INC[@]}"   "$ROOT/components/espb/src/espb_heap_manager.c"   "$ROOT/tests/host_c/test_heap_manager.c"   -o "$OUT/test_heap_release"
"$OUT/test_heap_release"

gcc "${CFLAGS[@]}" -DCONFIG_ESPB_DEBUG_CHECKS=1 "${INC[@]}"   "$ROOT/components/espb/src/espb_heap_manager.c"   "$ROOT/tests/host_c/test_heap_manager.c"   -o "$OUT/test_heap_debug"
"$OUT/test_heap_debug"

# 2. Manager + Contracts + Binary CTL protocol
gcc "${CFLAGS[@]}" "${INC[@]}"   "$ROOT/components/espb/src/espb_blob_store.c"   "$ROOT/components/espb_manager/src/espb_contract.c"   "$ROOT/components/espb_manager/src/espb_contract_host.c"   "$ROOT/components/espb_manager/src/espb_manager.c"   "$ROOT/components/espb_manager/src/espb_mgr_ctl.c"   "$ROOT/tests/host_c/test_manager_ctl.c"   -o "$OUT/test_manager_ctl"
"$OUT/test_manager_ctl"

# 3. CoAP RFC 7252 codec
gcc "${CFLAGS[@]}" -I"$ROOT/components/espb_ctl_coap/include" \
  "$ROOT/components/espb_ctl_coap/src/espb_coap_codec.c" \
  "$ROOT/tests/host_c/test_coap_codec.c" \
  -o "$OUT/test_coap_codec"
"$OUT/test_coap_codec"
