cmake_minimum_required(VERSION 3.16)
set(EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/../../components")
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(espb_aot_jit_bench)

# GCC 14 diagnoses existing uint32_t debug-log format arguments in ESPB/libffi.
# Keep diagnostics visible, but do not make this benchmark-only fixture fail.
foreach(_target IN ITEMS __idf_espb __idf_libffi)
    if(TARGET ${_target})
        target_compile_options(${_target} PRIVATE -Wno-error=format)
    endif()
endforeach()
