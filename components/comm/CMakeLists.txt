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
    # wifi_raw_tx.o wraps ieee80211_raw_frame_sanity_check via --wrap so that
    # all calls to the library symbol are redirected to our __wrap_ version.
    # This replaced the previous strong-over-weak approach which broke in
    # IDF 5.5 where libnet80211 no longer declares the symbol as weak.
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

target_link_options(${COMPONENT_LIB} INTERFACE
    "-Wl,--wrap=ieee80211_raw_frame_sanity_check"
)
