# SPDX-License-Identifier: GPL-3.0-only
# For more information about build system see
# https://docs.espressif.com/projects/esp-idf/en/latest/api-guides/build-system.html
# The following five lines of boilerplate have to be in your project's
# CMakeLists in this exact order for cmake to work correctly
cmake_minimum_required(VERSION 3.16)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
# One component lock per chip, all tracked. The component manager writes the
# target into its lock and esp_tinyusb is an esp32s3-only dependency, so a
# single dependencies.lock was rewritten by every build of another chip.
# IDF_TARGET is known here: project.cmake has run __target_init.
idf_build_set_property(DEPENDENCIES_LOCK
                       "${CMAKE_CURRENT_LIST_DIR}/dependencies.lock.${IDF_TARGET}")
project(espilon-firmware)

# Every RISC-V target needs patches/riscv-vectors-espm-panic.patch applied to
# the ESP-IDF checkout for module-aware panic isolation to work (no per-cause
# exception hook exists there unlike Xtensa - see the patch file and
# components/espm/src/espm_panic.c for why). The test is on the architecture,
# not on a list of chips, so every RISC-V target is covered. Fail loudly here
# instead of shipping a firmware where a module crash still reboots the whole
# device.
idf_build_get_property(_espm_target_arch IDF_TARGET_ARCH)
if(_espm_target_arch STREQUAL "riscv")
    file(READ "$ENV{IDF_PATH}/components/riscv/vectors.S" _espm_vectors_content)
    string(FIND "${_espm_vectors_content}" "panic_from_exception, espm_riscv_exception_entry" _espm_patch_found)
    if(_espm_patch_found EQUAL -1)
        message(FATAL_ERROR
            "RISC-V panic-isolation patch is not applied to this ESP-IDF checkout.\n"
            "  cd $ENV{IDF_PATH} && patch -p1 --forward < ${CMAKE_SOURCE_DIR}/patches/riscv-vectors-espm-panic.patch\n"
            "Without it, a module crash reboots the whole device instead of being "
            "isolated - see patches/riscv-vectors-espm-panic.patch for the full explanation.")
    endif()
endif()
