/* Host stub of the generated sdkconfig.h, for test_usb.c only. It mirrors the
 * two symbols espm_usb.c reads, as every configs/esp32s3* sets them:
 * the device path is built only on CONFIG_IDF_TARGET_ESP32S3, and the console
 * is on USB-Serial-JTAG (CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG=y), which is what
 * makes w_usb_dev_start warn that USB-OTG takes the console away. */
#pragma once
#define CONFIG_IDF_TARGET_ESP32S3 1
#define CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG 1
