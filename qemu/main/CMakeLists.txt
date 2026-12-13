# Standalone QEMU test application. It does not replace the ESPB_WORK demo.
set(ESPB_REPO_ROOT "${CMAKE_CURRENT_LIST_DIR}/../..")
set(ESPB_SOURCE_MODULES "")

# The opcode-group corpus is independent from the removable JIT microbench corpus.
file(GLOB ESPB_GENERATED_SOURCE_MODULES "${ESPB_REPO_ROOT}/modules/opcode_groups/*.espb")
list(APPEND ESPB_SOURCE_MODULES ${ESPB_GENERATED_SOURCE_MODULES})
list(REMOVE_DUPLICATES ESPB_SOURCE_MODULES)
if(NOT ESPB_SOURCE_MODULES)
    message(FATAL_ERROR "No ESPB opcode-group modules found in modules/opcode_groups")
endif()

if(DEFINED PYTHON AND EXISTS "${PYTHON}")
    set(ESPB_PYTHON "${PYTHON}")
else()
    find_program(ESPB_PYTHON NAMES python3 python REQUIRED)
endif()

# Prepare the normal interpreter/JIT corpus, preserving its existing test path.
set(ESPB_GENERATED_DIR "${CMAKE_CURRENT_LIST_DIR}")
execute_process(
    COMMAND "${ESPB_PYTHON}"
            "${ESPB_REPO_ROOT}/tools/qemu/prepare_dual_corpus.py"
            --output-dir "${ESPB_GENERATED_DIR}"
            --input-files ${ESPB_SOURCE_MODULES}
    RESULT_VARIABLE ESPB_CORPUS_RESULT
    COMMAND_ECHO STDOUT
)
if(NOT ESPB_CORPUS_RESULT EQUAL 0)
    message(FATAL_ERROR "Failed to prepare dual ESPB QEMU corpus: ${ESPB_CORPUS_RESULT}")
endif()

file(GLOB ESPB_TEST_MODULES "${ESPB_GENERATED_DIR}/interp__*.espb" "${ESPB_GENERATED_DIR}/jit__*.espb")
list(LENGTH ESPB_SOURCE_MODULES ESPB_SOURCE_COUNT)
list(LENGTH ESPB_TEST_MODULES ESPB_VARIANT_COUNT)
math(EXPR ESPB_EXPECTED_VARIANTS "${ESPB_SOURCE_COUNT} * 2")
if(NOT ESPB_VARIANT_COUNT EQUAL ESPB_EXPECTED_VARIANTS)
    message(FATAL_ERROR "Dual corpus mismatch: expected ${ESPB_EXPECTED_VARIANTS} variants, found ${ESPB_VARIANT_COUNT}")
endif()

# Build a separate embedded registry for benchmark-only pairs. The translator
# already creates the HOT JIT file and its byte-identical non-HOT interpreter
# twin, so no second flag-rewriting step is needed here.
set(ESPB_BENCH_JIT_MODULES "")
set(ESPB_BENCH_INTERPRETER_MODULES "")
if(DEFINED ENV{ESPB_JIT_BENCH_DIR} AND IS_DIRECTORY "$ENV{ESPB_JIT_BENCH_DIR}")
    file(GLOB ESPB_BENCH_JIT_SOURCES "$ENV{ESPB_JIT_BENCH_DIR}/*.jit.espb")
    foreach(ESPB_BENCH_JIT IN LISTS ESPB_BENCH_JIT_SOURCES)
        get_filename_component(ESPB_BENCH_JIT_NAME "${ESPB_BENCH_JIT}" NAME)
        string(REGEX REPLACE "\\.jit\\.espb$" "" ESPB_BENCH_STEM "${ESPB_BENCH_JIT_NAME}")
        set(ESPB_BENCH_INTERPRETER "$ENV{ESPB_JIT_BENCH_DIR}/${ESPB_BENCH_STEM}.interpreter.espb")
        if(NOT EXISTS "${ESPB_BENCH_INTERPRETER}")
            message(FATAL_ERROR "Missing interpreter twin for JIT benchmark ${ESPB_BENCH_JIT_NAME}")
        endif()

        set(ESPB_BENCH_JIT_EMBED "bench_jit__${ESPB_BENCH_STEM}.espb")
        set(ESPB_BENCH_INTERP_EMBED "bench_interp__${ESPB_BENCH_STEM}.espb")
        configure_file("${ESPB_BENCH_JIT}" "${CMAKE_CURRENT_LIST_DIR}/${ESPB_BENCH_JIT_EMBED}" COPYONLY)
        configure_file("${ESPB_BENCH_INTERPRETER}" "${CMAKE_CURRENT_LIST_DIR}/${ESPB_BENCH_INTERP_EMBED}" COPYONLY)
        list(APPEND ESPB_BENCH_JIT_MODULES "${ESPB_BENCH_JIT_EMBED}")
        list(APPEND ESPB_BENCH_INTERPRETER_MODULES "${ESPB_BENCH_INTERP_EMBED}")
    endforeach()
endif()

set(ESPB_BENCH_MODULES ${ESPB_BENCH_INTERPRETER_MODULES} ${ESPB_BENCH_JIT_MODULES})
list(LENGTH ESPB_BENCH_JIT_MODULES ESPB_BENCH_CASE_COUNT)
list(LENGTH ESPB_BENCH_MODULES ESPB_BENCH_VARIANT_COUNT)
math(EXPR ESPB_BENCH_EXPECTED_VARIANTS "${ESPB_BENCH_CASE_COUNT} * 2")
if(NOT ESPB_BENCH_VARIANT_COUNT EQUAL ESPB_BENCH_EXPECTED_VARIANTS)
    message(FATAL_ERROR "JIT benchmark pair mismatch: expected ${ESPB_BENCH_EXPECTED_VARIANTS}, found ${ESPB_BENCH_VARIANT_COUNT}")
endif()

set(ESPB_MODULE_HEADER "${CMAKE_CURRENT_BINARY_DIR}/espb_embedded_modules.h")
set(ESPB_MODULE_SOURCE "${CMAKE_CURRENT_BINARY_DIR}/espb_embedded_modules.cpp")
file(WRITE "${ESPB_MODULE_HEADER}" [=[
#pragma once
#include <stddef.h>
#include <stdint.h>
typedef struct {
    const char *name;
    const uint8_t *data;
    size_t size;
} EspbEmbeddedModule;
extern const EspbEmbeddedModule espb_embedded_modules[];
extern const size_t espb_embedded_module_count;
extern const EspbEmbeddedModule espb_bench_modules[];
extern const size_t espb_bench_module_count;
]=])

file(WRITE "${ESPB_MODULE_SOURCE}" "#include <stdint.h>\n#include \"espb_embedded_modules.h\"\n")
set(ESPB_MODULE_ENTRIES "")
set(ESPB_EMBED_FILES "")
foreach(ESPB_FILE IN LISTS ESPB_TEST_MODULES)
    get_filename_component(ESPB_NAME "${ESPB_FILE}" NAME)
    list(APPEND ESPB_EMBED_FILES "${ESPB_NAME}")
    string(REPLACE "." "_" ESPB_SYMBOL_SUFFIX "${ESPB_NAME}")
    set(ESPB_START "_binary_${ESPB_SYMBOL_SUFFIX}_start")
    set(ESPB_END "_binary_${ESPB_SYMBOL_SUFFIX}_end")
    file(APPEND "${ESPB_MODULE_SOURCE}"
        "extern const uint8_t ${ESPB_START}[] asm(\"${ESPB_START}\");\n"
        "extern const uint8_t ${ESPB_END}[] asm(\"${ESPB_END}\");\n")
    string(APPEND ESPB_MODULE_ENTRIES
        "{\"${ESPB_NAME}\", ${ESPB_START}, (size_t)(${ESPB_END} - ${ESPB_START})},\n")
endforeach()
file(APPEND "${ESPB_MODULE_SOURCE}"
    "const EspbEmbeddedModule espb_embedded_modules[] = {\n${ESPB_MODULE_ENTRIES}};\n"
    "const size_t espb_embedded_module_count = sizeof(espb_embedded_modules) / sizeof(espb_embedded_modules[0]);\n")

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
    "const size_t espb_bench_module_count = ${ESPB_BENCH_VARIANT_COUNT};\n"
)

set(ESPB_NATIVE_SOURCE_TESTS
    "${ESPB_REPO_ROOT}/tests/bytecode_groups/04_control_flow.c"
    "${ESPB_REPO_ROOT}/tests/bytecode_groups/05_select_convert.c"
    "${ESPB_REPO_ROOT}/tests/bytecode_groups/10_freertos_timer.c"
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

idf_component_register(
    SRCS "main.cpp" "jit_bench.cpp" "${ESPB_MODULE_SOURCE}" "${ESPB_BENCH_MODULE_SOURCE}" ${ESPB_NATIVE_SOURCE_TESTS}
    INCLUDE_DIRS "." "${CMAKE_CURRENT_BINARY_DIR}" "${ESPB_REPO_ROOT}/main"
    REQUIRES espb esp_timer esp_hw_support esp_system freertos
    EMBED_FILES ${ESPB_EMBED_FILES} ${ESPB_BENCH_EMBED_FILES}
)

# Must run after idf_component_register: set_source_files_properties is not
# scriptable during the component requirements scan phase.
set_source_files_properties(
    "${ESPB_REPO_ROOT}/tests/bytecode_groups/04_control_flow.c"
    PROPERTIES COMPILE_DEFINITIONS "app_main=espb_native_source_control_flow"
)
set_source_files_properties(
    "${ESPB_REPO_ROOT}/tests/bytecode_groups/05_select_convert.c"
    PROPERTIES COMPILE_DEFINITIONS "app_main=espb_native_source_select_convert"
)
set_source_files_properties(
    "${ESPB_REPO_ROOT}/tests/bytecode_groups/10_freertos_timer.c"
    PROPERTIES COMPILE_DEFINITIONS "app_main=espb_native_source_freertos_timer"
)
set_source_files_properties(
    "${ESPB_REPO_ROOT}/tests/jit_bench/01_arithmetic.c"
    PROPERTIES COMPILE_DEFINITIONS "app_main=espb_native_bench_arithmetic"
)
set_source_files_properties(
    "${ESPB_REPO_ROOT}/tests/jit_bench/02_branches.c"
    PROPERTIES COMPILE_DEFINITIONS "app_main=espb_native_bench_branches"
)
set_source_files_properties(
    "${ESPB_REPO_ROOT}/tests/jit_bench/03_memory.c"
    PROPERTIES COMPILE_DEFINITIONS "app_main=espb_native_bench_memory"
)
set_source_files_properties(
    "${ESPB_REPO_ROOT}/tests/jit_bench/04_calls.c"
    PROPERTIES COMPILE_DEFINITIONS "app_main=espb_native_bench_calls"
)

set_source_files_properties(
    "${ESPB_REPO_ROOT}/tests/jit_bench/05_mul_imm.c"
    PROPERTIES COMPILE_DEFINITIONS "app_main=espb_native_bench_mul_imm"
)

set_source_files_properties(
    "${ESPB_REPO_ROOT}/tests/jit_bench/06_ssa_leaf.c"
    PROPERTIES COMPILE_DEFINITIONS "app_main=espb_native_bench_ssa_leaf_body"
)

set_source_files_properties(
    "${ESPB_REPO_ROOT}/tests/jit_bench/07_fibonacci.c"
    PROPERTIES COMPILE_DEFINITIONS "app_main=espb_native_bench_fibonacci"
)

set_source_files_properties(
    "${ESPB_REPO_ROOT}/tests/jit_bench/08_register_pressure.c"
    PROPERTIES COMPILE_DEFINITIONS "app_main=espb_native_bench_register_pressure"
)

set_source_files_properties(
    "${ESPB_REPO_ROOT}/tests/jit_bench/09_i64_register_pressure.c"
    PROPERTIES COMPILE_DEFINITIONS "app_main=espb_native_bench_i64_register_pressure"
)

set_source_files_properties(
    "${ESPB_REPO_ROOT}/tests/jit_bench/10_i64_call_live_through.c"
    PROPERTIES COMPILE_DEFINITIONS "app_main=espb_native_bench_i64_call_live_through"
)

# Native baselines must use the same -Og optimization level as the LLVM
# bitcode pipeline. Otherwise -Os native code makes JIT/Native ratios
# systematically misleading, especially on short leaf probes.
file(GLOB ESPB_NATIVE_BENCH_SOURCES "${ESPB_REPO_ROOT}/tests/jit_bench/*.c")
set_source_files_properties(
    ${ESPB_NATIVE_BENCH_SOURCES}
    PROPERTIES COMPILE_OPTIONS "-Og"
)
