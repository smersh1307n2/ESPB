if(IDF_TARGET STREQUAL "esp32")
    set(ESPB_AOT_FETCH_PROBE_SRC "aot_fetch_probe_xtensa.S")
else()
    set(ESPB_AOT_FETCH_PROBE_SRC "")
endif()

set(ESPB_REPO_ROOT "${CMAKE_CURRENT_LIST_DIR}/../../..")
set(ESPB_BENCH_DIR "$ENV{ESPB_JIT_BENCH_DIR}")
if(NOT IS_DIRECTORY "${ESPB_BENCH_DIR}")
    message(FATAL_ERROR "ESPB_JIT_BENCH_DIR must point to the paired 10-case .espb artifact")
endif()

file(GLOB ESPB_BENCH_JIT_SOURCES "${ESPB_BENCH_DIR}/*.jit.espb")
list(SORT ESPB_BENCH_JIT_SOURCES)
list(LENGTH ESPB_BENCH_JIT_SOURCES ESPB_BENCH_CASE_COUNT)
if(NOT ESPB_BENCH_CASE_COUNT EQUAL 10)
    message(FATAL_ERROR "Expected exactly 10 paired JIT modules, found ${ESPB_BENCH_CASE_COUNT}")
endif()

set(ESPB_BENCH_EMBED_FILES "")
set(ESPB_BENCH_MODULE_DECLARATIONS "")
set(ESPB_BENCH_MODULE_ENTRIES "")
foreach(ESPB_JIT IN LISTS ESPB_BENCH_JIT_SOURCES)
    get_filename_component(ESPB_JIT_NAME "${ESPB_JIT}" NAME)
    string(REGEX REPLACE "\\.jit\\.espb$" "" ESPB_STEM "${ESPB_JIT_NAME}")
    set(ESPB_INTERP "${ESPB_BENCH_DIR}/${ESPB_STEM}.interpreter.espb")
    if(NOT EXISTS "${ESPB_INTERP}")
        message(FATAL_ERROR "Missing interpreter twin for ${ESPB_STEM}")
    endif()

    set(ESPB_JIT_EMBED "bench_jit__${ESPB_STEM}.espb")
    set(ESPB_INTERP_EMBED "bench_interp__${ESPB_STEM}.espb")
    configure_file("${ESPB_JIT}" "${CMAKE_CURRENT_LIST_DIR}/${ESPB_JIT_EMBED}" COPYONLY)
    configure_file("${ESPB_INTERP}" "${CMAKE_CURRENT_LIST_DIR}/${ESPB_INTERP_EMBED}" COPYONLY)
    list(APPEND ESPB_BENCH_EMBED_FILES "${ESPB_JIT_EMBED}" "${ESPB_INTERP_EMBED}")

    foreach(ESPB_FILE IN ITEMS "${ESPB_JIT_EMBED}" "${ESPB_INTERP_EMBED}")
        string(REPLACE "." "_" ESPB_SYMBOL_SUFFIX "${ESPB_FILE}")
        string(APPEND ESPB_BENCH_MODULE_DECLARATIONS
            "extern const uint8_t _binary_${ESPB_SYMBOL_SUFFIX}_start[] asm(\"_binary_${ESPB_SYMBOL_SUFFIX}_start\");\n"
            "extern const uint8_t _binary_${ESPB_SYMBOL_SUFFIX}_end[] asm(\"_binary_${ESPB_SYMBOL_SUFFIX}_end\");\n")
        string(APPEND ESPB_BENCH_MODULE_ENTRIES
            "{\"${ESPB_FILE}\", _binary_${ESPB_SYMBOL_SUFFIX}_start, (size_t)(_binary_${ESPB_SYMBOL_SUFFIX}_end - _binary_${ESPB_SYMBOL_SUFFIX}_start)},\n")
    endforeach()
endforeach()

set(ESPB_BENCH_REGISTRY "${CMAKE_CURRENT_BINARY_DIR}/espb_embedded_modules.cpp")
file(WRITE "${ESPB_BENCH_REGISTRY}"
    "#include <stdint.h>\n#include \"espb_embedded_modules.h\"\n"
    "${ESPB_BENCH_MODULE_DECLARATIONS}\n"
    "const EspbEmbeddedModule espb_bench_modules[] = {\n${ESPB_BENCH_MODULE_ENTRIES}};\n"
    "const size_t espb_bench_module_count = 20;\n")
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/espb_embedded_modules.h"
    "#pragma once\n#include <stddef.h>\n#include <stdint.h>\n"
    "typedef struct { const char *name; const uint8_t *data; size_t size; } EspbEmbeddedModule;\n"
    "extern const EspbEmbeddedModule espb_bench_modules[];\nextern const size_t espb_bench_module_count;\n")

set(ESPB_NATIVE_BENCH_SOURCES
    "${ESPB_REPO_ROOT}/tests/jit_bench/01_arithmetic.c"
    "${ESPB_REPO_ROOT}/tests/jit_bench/02_branches.c"
    "${ESPB_REPO_ROOT}/tests/jit_bench/03_memory.c"
    "${ESPB_REPO_ROOT}/tests/jit_bench/04_calls.c"
    "${ESPB_REPO_ROOT}/tests/jit_bench/05_mul_imm.c"
    "${ESPB_REPO_ROOT}/tests/jit_bench/06_ssa_leaf.c"
    "${ESPB_REPO_ROOT}/tests/jit_bench/07_fibonacci.c"
    "${ESPB_REPO_ROOT}/tests/jit_bench/08_register_pressure.c"
    "${ESPB_REPO_ROOT}/tests/jit_bench/09_i64_register_pressure.c"
    "${ESPB_REPO_ROOT}/tests/jit_bench/10_i64_call_live_through.c"
)
set(ESPB_NATIVE_BENCH_NAMES arithmetic branches memory calls mul_imm ssa_leaf fibonacci register_pressure i64_register_pressure i64_call_live_through)
if(NOT CMAKE_SCRIPT_MODE_FILE)
set(ESPB_NATIVE_BENCH_INDEX 0)
foreach(ESPB_SOURCE IN LISTS ESPB_NATIVE_BENCH_SOURCES)
    list(GET ESPB_NATIVE_BENCH_NAMES ${ESPB_NATIVE_BENCH_INDEX} ESPB_NATIVE_NAME)
    set_source_files_properties("${ESPB_SOURCE}" PROPERTIES
        COMPILE_DEFINITIONS "app_main=espb_native_bench_${ESPB_NATIVE_NAME}"
        COMPILE_OPTIONS "-Og")
    math(EXPR ESPB_NATIVE_BENCH_INDEX "${ESPB_NATIVE_BENCH_INDEX} + 1")
endforeach()
endif()

idf_component_register(
    SRCS "aot_jit_bench.cpp" "${ESPB_BENCH_REGISTRY}" "${ESPB_AOT_FETCH_PROBE_SRC}" ${ESPB_NATIVE_BENCH_SOURCES}
    INCLUDE_DIRS "." "${CMAKE_CURRENT_BINARY_DIR}"
        "${ESPB_REPO_ROOT}/main"
    REQUIRES espb esp_timer esp_hw_support esp_system esp_partition spi_flash freertos
    EMBED_FILES ${ESPB_BENCH_EMBED_FILES}
)

