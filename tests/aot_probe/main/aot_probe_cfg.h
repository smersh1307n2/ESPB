#pragma once

#include "sdkconfig.h"

#define ESPB_AOT_GOT_SLOTS 128u
#define ESPB_AOT_GOT_SIZE  (ESPB_AOT_GOT_SLOTS * 4u) /* 512 bytes */

#if defined(CONFIG_IDF_TARGET_ESP32)
/* Top 512 B of dram0_0_seg SRAM2 (below ROM data at 0x3FFE0000). */
#define ESPB_AOT_GOT_BASE  0x3FFDFE00u
#define ESPB_AOT_ARCH_NAME "esp32-xtensa"
#elif defined(CONFIG_IDF_TARGET_ESP32C3)
/* 512 B near top of dram0_0_seg (below ROM boundary at 0x3FCCE710). */
#define ESPB_AOT_GOT_BASE  0x3FCCE000u
#define ESPB_AOT_ARCH_NAME "esp32c3-riscv"
#else
#error "Unsupported IDF target for AOT probe"
#endif
