set(ESPB_MODULE_FILES
    "01_integer32.interpreter.espb"
    "01_integer32.jit.espb"
    "02_integer64.interpreter.espb"
    "02_integer64.jit.espb"
    "03_float.interpreter.espb"
    "03_float.jit.espb"
    "04_control_flow.interpreter.espb"
    "04_control_flow.jit.espb"
    "05_select_convert.interpreter.espb"
    "05_select_convert.jit.espb"
    "06_memory.interpreter.espb"
    "06_memory.jit.espb"
    "07_calls_callbacks.interpreter.espb"
    "07_calls_callbacks.jit.espb"
    "08_atomics.interpreter.espb"
    "08_atomics.jit.espb"
    "09_freertos_task.interpreter.espb"
    "09_freertos_task.jit.espb"
    "10_freertos_timer.interpreter.espb"
    "10_freertos_timer.jit.espb"
    "11_fibonacci.interpreter.espb"
    "11_fibonacci.jit.espb"
    "12_fibonacci_performance.interpreter.espb"
    "12_fibonacci_performance.jit.espb"
    "13_all_tests.interpreter.espb"
    "13_all_tests.jit.espb"
)

set(ESPB_REPO_ROOT "${CMAKE_CURRENT_LIST_DIR}/..")
set(ESPB_BENCH_JIT_MODULES "")
set(ESPB_BENCH_INTERPRETER_MODULES "")
if(DEFINED ENV{ESPB_JIT_BENCH_DIR} AND IS_DIRECTORY "$ENV{ESPB_JIT_BENCH_DIR}")
    file(GLOB ESPB_BENCH_JIT_SOURCES "$ENV{ESPB_JIT_BENCH_DIR}/*.jit.espb")
    foreach(ESPB_BENCH_JIT IN LISTS ESPB_BENCH_JIT_SOURCES)
        get_filename_component(ESPB_BENCH_JIT_NAME "${ESPB_BENCH_JIT}" NAME)
        string(REGEX REPLACE "\\.jit\\.espb$" "" ESPB_BENCH_STEM "${ESPB_BENCH_JIT_NAME}")
        set(ESPB_BENCH_INTERPRETER "$ENV{ESPB_JIT_BENCH_DIR}/${ESPB_BENCH_STEM}.interpreter.espb")
        if(NOT EXISTS "${ESPB_BENCH_INTERPRETER}")
            message(FATAL_ERROR "Missing interpreter twin for ${ESPB_BENCH_JIT_NAME}")
        endif()
        set(ESPB_BENCH_JIT_EMBED "bench_jit__${ESPB_BENCH_STEM}.espb")
        set(ESPB_BENCH_INTERP_EMBED "bench_interp__${ESPB_BENCH_STEM}.espb")
        configure_file("${ESPB_BENCH_JIT}" "${CMAKE_CURRENT_LIST_DIR}/${ESPB_BENCH_JIT_EMBED}" COPYONLY)
        configure_file("${ESPB_BENCH_INTERPRETER}" "${CMAKE_CURRENT_LIST_DIR}/${ESPB_BENCH_INTERP_EMBED}" COPYONLY)
        list(APPEND ESPB_BENCH_JIT_MODULES "${ESPB_BENCH_JIT_EMBED}")
        list(APPEND ESPB_BENCH_INTERPRETER_MODULES "${ESPB_BENCH_INTERP_EMBED}")
    endforeach()
endif()
list(LENGTH ESPB_BENCH_JIT_MODULES ESPB_BENCH_CASE_COUNT)
if(ESPB_BENCH_CASE_COUNT GREATER 0 AND NOT ESPB_BENCH_CASE_COUNT EQUAL 10)
    message(FATAL_ERROR "Expected exactly 10 paired JIT benchmark cases, found ${ESPB_BENCH_CASE_COUNT}")
endif()
set(ESPB_BENCH_MODULES ${ESPB_BENCH_INTERPRETER_MODULES} ${ESPB_BENCH_JIT_MODULES})

# Generate the embedded module registry used by the same benchmark runner as QEMU.
set(ESPB_BENCH_MODULE_SOURCE "${CMAKE_CURRENT_BINARY_DIR}/espb_embedded_bench_modules.cpp")
set(ESPB_BENCH_MODULE_ENTRIES "")
set(ESPB_BENCH_MODULE_DECLARATIONS "")
set(ESPB_BENCH_EMBED_FILES "")
foreach(ESPB_FILE IN LISTS ESPB_BENCH_MODULES)
    list(APPEND ESPB_BENCH_EMBED_FILES "${ESPB_FILE}")
    string(REPLACE "." "_" ESPB_SYMBOL_SUFFIX "${ESPB_FILE}")
    set(ESPB_START "_binary_${ESPB_SYMBOL_SUFFIX}_start")
    set(ESPB_END "_binary_${ESPB_SYMBOL_SUFFIX}_end")
    string(APPEND ESPB_BENCH_MODULE_DECLARATIONS
        "extern const uint8_t ${ESPB_START}[] asm(\"${ESPB_START}\");\n"
        "extern const uint8_t ${ESPB_END}[] asm(\"${ESPB_END}\");\n")
    string(APPEND ESPB_BENCH_MODULE_ENTRIES
        "{\"${ESPB_FILE}\", ${ESPB_START}, (size_t)(${ESPB_END} - ${ESPB_START})},\n")
endforeach()
if(ESPB_BENCH_MODULE_ENTRIES STREQUAL "")
    set(ESPB_BENCH_MODULE_ENTRIES "{nullptr, nullptr, 0},\n")
endif()
file(WRITE "${ESPB_BENCH_MODULE_SOURCE}"
    "#include <stdint.h>\n#include \"espb_embedded_modules.h\"\n"
    "${ESPB_BENCH_MODULE_DECLARATIONS}\n"
    "const EspbEmbeddedModule espb_bench_modules[] = {\n${ESPB_BENCH_MODULE_ENTRIES}};\n"
    "const size_t espb_bench_module_count = ${ESPB_BENCH_CASE_COUNT} * 2;\n"
)
set(ESPB_BENCH_MODULE_HEADER "${CMAKE_CURRENT_BINARY_DIR}/espb_embedded_modules.h")
file(WRITE "${ESPB_BENCH_MODULE_HEADER}" [=[
#pragma once
#include <stddef.h>
#include <stdint.h>
typedef struct { const char *name; const uint8_t *data; size_t size; } EspbEmbeddedModule;
extern const EspbEmbeddedModule espb_bench_modules[];
extern const size_t espb_bench_module_count;
]=])

if(ESPB_BENCH_CASE_COUNT EQUAL 10)
    set(ESPB_BENCH_RUNNER_SOURCE "physical_jit_bench.cpp")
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
else()
    set(ESPB_BENCH_RUNNER_SOURCE "jit_bench_stub.cpp")
    set(ESPB_NATIVE_BENCH_SOURCES "")
endif()

idf_component_register(
    SRCS "main.cpp" "${ESPB_BENCH_RUNNER_SOURCE}" "${ESPB_BENCH_MODULE_SOURCE}" ${ESPB_NATIVE_BENCH_SOURCES}
    INCLUDE_DIRS "." "${CMAKE_CURRENT_BINARY_DIR}" "${ESPB_REPO_ROOT}/main"
    REQUIRES espb esp_timer esp_hw_support esp_system freertos
    EMBED_FILES ${ESPB_MODULE_FILES} ${ESPB_BENCH_EMBED_FILES}
)
set(ESPB_NATIVE_BENCH_NAMES
    arithmetic branches memory calls mul_imm ssa_leaf_body fibonacci
    register_pressure i64_register_pressure i64_call_live_through
)
set(ESPB_NATIVE_BENCH_INDEX 0)
foreach(ESPB_SOURCE IN LISTS ESPB_NATIVE_BENCH_SOURCES)
    list(GET ESPB_NATIVE_BENCH_NAMES ${ESPB_NATIVE_BENCH_INDEX} ESPB_NATIVE_NAME)
    set_source_files_properties("${ESPB_SOURCE}" PROPERTIES
        COMPILE_DEFINITIONS "app_main=espb_native_bench_${ESPB_NATIVE_NAME}"
        COMPILE_OPTIONS "-Og"
    )
    math(EXPR ESPB_NATIVE_BENCH_INDEX "${ESPB_NATIVE_BENCH_INDEX} + 1")
endforeach()
