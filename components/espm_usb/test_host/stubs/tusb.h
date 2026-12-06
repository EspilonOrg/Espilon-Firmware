/* Host test stand-in for the TinyUSB 0.21 names espm_usb.c uses. */
#pragma once
#include <stdint.h>
#include <stdbool.h>
#define CFG_TUD_MSC 1
#define CFG_TUD_HID 1
#define CFG_TUD_VENDOR 0
#define CFG_TUD_API_V0_19_COMPAT 0
#define CFG_TUD_ENDPOINT0_SIZE 64
#define TUSB_DESC_DEVICE 1
typedef struct __attribute__((packed)) {
    uint8_t bLength, bDescriptorType; uint16_t bcdUSB;
    uint8_t bDeviceClass, bDeviceSubClass, bDeviceProtocol, bMaxPacketSize0;
    uint16_t idVendor, idProduct, bcdDevice;
    uint8_t iManufacturer, iProduct, iSerialNumber, bNumConfigurations;
} tusb_desc_device_t;
#define U16_TO_U8S_LE(x) (uint8_t)((x) & 0xff), (uint8_t)(((x) >> 8) & 0xff)
#define TUD_CONFIG_DESC_LEN 9
#define TUD_CONFIG_DESCRIPTOR(n, itf, str, total, attr, ma) 9, 2, U16_TO_U8S_LE(total), itf, n, str, (uint8_t)(0x80 | (attr)), (ma) / 2
#define TUD_MSC_DESC_LEN (9 + 7 + 7)
#define TUD_MSC_DESCRIPTOR(itf, str, epout, epin, eps) 9, 4, itf, 0, 2, 8, 6, 80, str, 7, 5, epout, 2, U16_TO_U8S_LE(eps), 0, 7, 5, epin, 2, U16_TO_U8S_LE(eps), 0
#define HID_ITF_PROTOCOL_KEYBOARD 1
#define TUD_HID_DESC_LEN (9 + 9 + 7)
#define TUD_HID_DESCRIPTOR(itf, str, proto, rlen, epin, eps, iv) 9, 4, itf, 0, 1, 3, (proto) ? 1 : 0, proto, str, 9, 0x21, U16_TO_U8S_LE(0x0111), 0, 1, 0x22, U16_TO_U8S_LE(rlen), 7, 5, epin, 3, U16_TO_U8S_LE(eps), iv
typedef struct __attribute__((packed)) {
    union { struct __attribute__((packed)) { uint8_t recipient : 5; uint8_t type : 2; uint8_t direction : 1; } bmRequestType_bit; uint8_t bmRequestType; };
    uint8_t bRequest; uint16_t wValue, wIndex, wLength;
} tusb_control_request_t;
#define TUSB_REQ_TYPE_VENDOR 2
#define TUSB_DIR_IN 1
enum { CONTROL_STAGE_IDLE, CONTROL_STAGE_SETUP, CONTROL_STAGE_DATA, CONTROL_STAGE_ACK };
typedef int hid_report_type_t;
#define SCSI_SENSE_ILLEGAL_REQUEST 0x05
void tud_connect(void);
void tud_disconnect(void);
bool tud_mounted(void);
bool tud_control_xfer(uint8_t rh, tusb_control_request_t const *r, void *b, uint16_t l);
bool tud_hid_report(uint8_t id, void const *r, uint16_t l);
bool tud_msc_set_sense(uint8_t lun, uint8_t key, uint8_t asc, uint8_t ascq);
