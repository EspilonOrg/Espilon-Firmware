/* SPDX-License-Identifier: GPL-3.0-only */
/* Host stub: just the NVS surface crypto_init() reads (stubs.c). */
#pragma once
#include <stddef.h>
#include <stdint.h>
typedef int esp_err_t;
#define ESP_OK                0
#define ESP_ERR_NVS_NOT_FOUND 0x1102
typedef uint32_t nvs_handle_t;
typedef enum { NVS_READONLY, NVS_READWRITE } nvs_open_mode_t;
const char *esp_err_to_name(esp_err_t code);
esp_err_t nvs_open_from_partition(const char *part, const char *ns,
                                  nvs_open_mode_t mode, nvs_handle_t *out);
esp_err_t nvs_get_blob(nvs_handle_t h, const char *key, void *out, size_t *len);
esp_err_t nvs_get_str(nvs_handle_t h, const char *key, char *out, size_t *len);
void      nvs_close(nvs_handle_t h);
