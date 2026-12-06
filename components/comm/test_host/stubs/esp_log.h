/* SPDX-License-Identifier: GPL-3.0-only */
/* Host stub: ESP_LOGx compiled out (the tests read state, not logs). */
#pragma once
#define ESP_LOGE(tag, ...) ((void)(tag))
#define ESP_LOGW(tag, ...) ((void)(tag))
#define ESP_LOGI(tag, ...) ((void)(tag))
#define ESP_LOGD(tag, ...) ((void)(tag))
