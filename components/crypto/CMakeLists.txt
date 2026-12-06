# SPDX-License-Identifier: GPL-3.0-only
idf_component_register(
    SRCS "crypto.c"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES
        mbedtls
        nvs_flash
        espm
        nanopb
)
