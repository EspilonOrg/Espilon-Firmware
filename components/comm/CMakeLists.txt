# SPDX-License-Identifier: GPL-3.0-only
idf_component_register(
    SRCS
        "dispatch.c"
        "com.c"
        "transport.c"
        "wifi.c"
        "wifi_raw_tx.c"
        "gprs.c"
        "messages.c"
        "tun_hooks.c"
        "process.c"
        "loader.c"
        "ota.c"
        "nvs_config.c"
    INCLUDE_DIRS "include"
    # wifi_raw_tx.o defines a strong ieee80211_raw_frame_sanity_check that must
    # override the (weakened) one in libnet80211. Our object provides only that
    # symbol, and the weak library copy already satisfies the reference, so the
    # linker never extracts our object from libcomm.a on its own. WHOLE_ARCHIVE
    # forces every comm object into the image, our strong definition included,
    # and strong-over-weak resolves the rest. See wifi_raw_tx.c.
    WHOLE_ARCHIVE
    REQUIRES
        nanopb
    PRIV_REQUIRES
        crypto
        mbedtls
        lwip
        esp_wifi
        esp_event
        esp_netif
        esp_timer
        esp_https_ota
        app_update
        driver
        freertos
        espm
        espressif__esp_modem
)
