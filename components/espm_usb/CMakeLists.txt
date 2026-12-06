# SPDX-License-Identifier: GPL-3.0-only
# USB-device glue: neutral TinyUSB transport behind the 16 ESPM USB syscalls.
#
# The syscall table (espm_sys_t) is filled by the ESPM submodule's
# espm_syscall_init(), which leaves the 16 USB slots NULL. We do NOT edit the
# submodule to wire them; instead we interpose on the final link with
# -Wl,--wrap=espm_syscall_init (see espm_usb.c: __wrap_espm_syscall_init) and
# fill the USB slots right after the real init returns.

set(usb_srcs "espm_usb.c")

set(usb_reqs "espm" "freertos")
if(CONFIG_IDF_TARGET_ESP32S3)
    # esp_tinyusb comes from the component manager (idf_component.yml).
    # esp_driver_usb_serial_jtag lets us hand the shared PHY over to USB-OTG.
    list(APPEND usb_reqs "esp_tinyusb" "esp_driver_usb_serial_jtag")
endif()

idf_component_register(
    SRCS ${usb_srcs}
    INCLUDE_DIRS "include"
    REQUIRES ${usb_reqs}
    WHOLE_ARCHIVE
)

# Enable TinyUSB MSC (Mass Storage Class) for S3 only
if(CONFIG_IDF_TARGET_ESP32S3)
    idf_component_set_property(${COMPONENT_NAME} COMPILE_DEFINITIONS
        "CFG_TUD_MSC=1"
        "CFG_TUD_MSC_BUFSIZE=512"
    )
endif()
# WHOLE_ARCHIVE: the wrapper (__wrap_espm_syscall_init) and the strong override
# (espm_usb_detach_on_teardown) are only referenced from the ESPM archive via a
# --wrap-generated undefined symbol and a weak symbol. Neither pulls an archive
# member under normal link ordering, so force every object of this component
# into the image (same treatment comm already gets).

# Interpose on espm_syscall_init at link time so the firmware can fill the USB
# slots without touching the ESPM submodule. --wrap must be set on the final
# executable link, hence idf_build_set_property rather than target_link_options.
idf_build_set_property(LINK_OPTIONS "-Wl,--wrap=espm_syscall_init" APPEND)
