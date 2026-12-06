# SPDX-License-Identifier: GPL-3.0-only
idf_component_register(
    SRCS "espilon.c"
    INCLUDE_DIRS "."
    REQUIRES nvs_flash comm crypto espm espm_usb
)
