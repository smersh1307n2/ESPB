# ESPB shared runtime, selected execution engine, and libffi.

# 1. Shared module/runtime sources. The bytecode execution body inside
#    espb_interpreter_runtime_oc.c is guarded by CONFIG_ESPB_INTERPRETER_ENABLED;
#    its ExecutionContext lifecycle remains shared with JIT-only callbacks.
set(ESPB_SRCS
    "src/espb_heap_manager.c"
    "src/espb_cpp_symbols.cpp"
    "src/espb_interpreter_reader.c"
    "src/espb_interpreter_parser.c"
    "src/espb_interpreter_runtime.c"
    "src/espb_interpreter_runtime_oc.c"
    "src/espb_host_symbols.c"
    "src/espb_callback_system.c"
    "src/ffi_freertos.c"
    "src/iram_pool_wrapper.c"
    "src/espb_api.c"
    "src/espb_jit_cache.c"
    "src/espb_jit_dispatcher.c"
    "src/espb_jit_import_call.c"
    "src/espb_jit_indirect_ptr.c"
    "src/espb_jit_globals.c"
    "src/espb_jit_helpers.c"
    "src/espb_exec_memory.c"
    "src/espb_runtime_alloca.c"
    "src/espb_runtime_call_import_basic.c"
    "src/espb_runtime_ffi_call.c"
    "src/espb_runtime_ffi_types.c"
    "src/espb_runtime_ffi_pack.c"
)

# JIT compiler/precompiler sources are omitted entirely in interpreter-only builds.
if(CONFIG_ESPB_JIT_ENABLED)
    list(APPEND ESPB_SRCS
        "src/espb_jit_precompile.c"
    )
endif()

# --- Architecture-specific sources ---
# JIT backends: RISC-V and Xtensa both use the shared SSA physical-register
# pipeline (espb_jit_ssa_pipeline.h) with arch-specific emit/allocator files.
#
# Notes:
# - Use CONFIG_IDF_TARGET_ARCH_* (from sdkconfig) instead of enumerating chips.
# - Also build only when CONFIG_ESPB_JIT_ENABLED is enabled, so JIT code doesn't get pulled
#   into builds where JIT is explicitly disabled.
if(CONFIG_ESPB_JIT_ENABLED AND CONFIG_IDF_TARGET_ARCH_RISCV)
    list(APPEND ESPB_SRCS "src/arch/jit_riscv.c")
endif()

if(CONFIG_ESPB_JIT_ENABLED AND CONFIG_IDF_TARGET_ARCH_XTENSA)
    list(APPEND ESPB_SRCS "src/arch/jit_xtensa.c")
    list(APPEND ESPB_SRCS "src/arch/jit_xtensa_ssa.c")
    list(APPEND ESPB_SRCS "src/arch/jit_xtensa_helpers.c")
endif()

if(CONFIG_ESPB_ENABLE_BLOB_STORE OR CONFIG_ESPB_ENABLE_AOT)
    list(APPEND ESPB_SRCS "src/espb_blob_store.c")
endif()

if(CONFIG_ESPB_ENABLE_AOT)
    list(APPEND ESPB_SRCS
        "src/espb_aot_got.c"
        "src/espb_aot_store.c"
        "src/espb_aot_compiler.c"
        "src/espb_aot_source.c"
    )
endif()

# 2. Регистрируем основной компонент espb
idf_component_register(SRCS ${ESPB_SRCS}
                      # Публичные заголовочные файлы компонента
                      INCLUDE_DIRS "include" "src"
                      # Приватные зависимости - наш компонент зависит от libffi и esp_timer
                      REQUIRES "libffi" "esp_timer" "driver" "esp_mm" "esp_partition"
)

# Добавляем директорию symbols как приватную (только для этого компонента)
target_include_directories(${COMPONENT_LIB} PRIVATE "symbols")


# 3. Добавляем флаги компилятора (если необходимо), как это было в main/CMakeLists.txt
target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-unused-function -Wno-return-type)
target_compile_options(${COMPONENT_LIB} PRIVATE $<$<COMPILE_LANGUAGE:C>:-std=gnu99>)
target_compile_options(${COMPONENT_LIB} PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-std=gnu++11>)

# JIT debug statistics (helper calls) stay off for CI builds: the forced
# ESPB_JIT_DEBUG=1 makes every JIT import call printf the raw argument bits
# as f32=%f/f64=%f, so newlib's dtoa has to format garbage denormals inside
# each JIT window. That dominates the QEMU runtime (jit_exec_us tens of
# seconds) and grows the process-global mprec caches inside the per-module
# heap-leak invariant windows, tripping the >512 B unload check. The
# per-file `#ifndef ESPB_JIT_DEBUG -> 0` defaults apply instead; enable the
# flag explicitly for a focused debugging session only.
target_compile_definitions(${COMPONENT_LIB} PRIVATE JIT_STATS=0 ESPB_JIT_DEBUG=0)
if(CONFIG_ESPB_ENABLE_AOT)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE ESPB_ENABLE_AOT=1 ESPB_ENABLE_AOT_GOT=1)
endif()

# Focused runtime diagnostics for ALLOCA in JIT-generated code.
if(CONFIG_ESPB_JIT_ALLOCA_TRACE)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE ESPB_JIT_ALLOCA_TRACE=1)
endif()

