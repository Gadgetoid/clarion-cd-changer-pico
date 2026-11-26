/* USB descriptors of the Clarion AutoPC's CD changer: interface 0 with bulk, interrupt and isochronous IN endpoints, the bulk endpoint first. */
#include "tusb.h"

#include "changer.h"
#include "diagnostics.h"

#define CONFIG_LENGTH (TUD_CONFIG_DESC_LEN + 9 + 3 * 7)

static const tusb_desc_device_t device_descriptor = {
    .bLength = sizeof(tusb_desc_device_t),
    .bDescriptorType = TUSB_DESC_DEVICE,
    .bcdUSB = 0x0110,
    .bDeviceClass = 0x00,
    .bDeviceSubClass = 0x00,
    .bDeviceProtocol = 0x00,
    .bMaxPacketSize0 = CFG_TUD_ENDPOINT0_SIZE,
    .idVendor = CHANGER_VENDOR_ID,
    .idProduct = CHANGER_PRODUCT_ID,
    .bcdDevice = 0x0100,
    .iManufacturer = 1,
    .iProduct = 2,
    .iSerialNumber = 0,
    .bNumConfigurations = 1,
};

static const uint8_t config_descriptor[CONFIG_LENGTH] = {
    TUD_CONFIG_DESCRIPTOR(1, 1, 0, CONFIG_LENGTH, 0x80, 100),
    9, TUSB_DESC_INTERFACE, 0, 0, 3, TUSB_CLASS_VENDOR_SPECIFIC, 0x00, 0x00, 0,
    7, TUSB_DESC_ENDPOINT, CHANGER_EP_DATA, TUSB_XFER_BULK, U16_TO_U8S_LE(CHANGER_DATA_PACKET), 0,
    7, TUSB_DESC_ENDPOINT, CHANGER_EP_STATUS, TUSB_XFER_INTERRUPT, U16_TO_U8S_LE(CHANGER_STATUS_PACKET), 1,
    7, TUSB_DESC_ENDPOINT, CHANGER_EP_AUDIO, TUSB_XFER_ISOCHRONOUS | TUSB_ISO_EP_ATT_ASYNCHRONOUS, U16_TO_U8S_LE(CHANGER_AUDIO_PACKET), 1,
};

static const char *strings[] = { NULL, "clarion-cd-changer-pico", "USB CD Changer" };

const uint8_t *tud_descriptor_device_cb(void) {
    diagnostics_reached(STAGE_DEVICE_DESCRIPTOR);
    return (const uint8_t *)&device_descriptor;
}

const uint8_t *tud_descriptor_configuration_cb(uint8_t index) {
    (void)index;
    diagnostics_reached(STAGE_CONFIG_DESCRIPTOR);
    return config_descriptor;
}

const uint16_t *tud_descriptor_string_cb(uint8_t index, uint16_t langid) {
    static uint16_t descriptor[32];
    (void)langid;
    uint8_t length;
    if (index == 0) {
        descriptor[1] = 0x0409;
        length = 1;
    } else {
        if (index >= TU_ARRAY_SIZE(strings)) return NULL;
        const char *text = strings[index];
        for (length = 0; text[length] && length < TU_ARRAY_SIZE(descriptor) - 1; length++) descriptor[1 + length] = (uint8_t)text[length];
    }
    descriptor[0] = (uint16_t)(TUSB_DESC_STRING << 8 | (2 * length + 2));
    return descriptor;
}
