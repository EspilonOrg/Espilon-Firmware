/* Host test stand-in: logs are counted, warnings are kept. */
#pragma once
#include <stdio.h>
typedef int esp_err_t;
#define ESP_OK 0
#define ESP_FAIL -1
typedef enum { ESP_LOG_NONE, ESP_LOG_ERROR, ESP_LOG_WARN, ESP_LOG_INFO } esp_log_level_t;
extern int  g_logw;
extern char g_last_logw[256];
#define ESP_LOGW(tag, ...) do { g_logw++; snprintf(g_last_logw, sizeof g_last_logw, __VA_ARGS__); } while (0)
#define ESP_LOGE(tag, ...) do { (void)(tag); } while (0)
#define ESP_LOGI(tag, ...) do { (void)(tag); } while (0)
#define DRAM_STR(s) (s)
#define ESP_DRAM_LOGW(tag, ...) do { (void)(tag); } while (0)
static inline void esp_log_level_set(const char *t, esp_log_level_t l) { (void)t; (void)l; }
