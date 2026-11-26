/* Answer atapiusb.dll as its CD changer: ATAPI packets in class request 0xF1, ATA-style status on the interrupt endpoint, replies on bulk, and CD-DA from flash on the isochronous endpoint at 75 sectors a second. */
#include <stdio.h>
#include <string.h>

#include "pico/time.h"
#include "tusb.h"
#include "device/dcd.h"
#include "device/usbd_pvt.h"

#include "changer.h"
#include "diagnostics.h"

#define REQUEST_PACKET   0xF1
#define PACKET_LENGTH    12

#define STATUS_READY     0x50
#define STATUS_DATA      0x58
#define STATUS_ERROR     0x51
#define STATUS_COMPLETE  0x5A
#define ERROR_NOT_READY  0x24
#define ERROR_ILLEGAL    0x54

#define OP_TEST_UNIT_READY 0x00
#define OP_READ_TOC        0x43
#define OP_STOP            0x4E
#define OP_LOAD_UNLOAD     0xA6
#define OP_MECHANISM       0xBD
#define OP_READ_CD         0xBE
#define OP_VENDOR_RESET    0xFF

#define SLOTS              6
#define SECTOR_BYTES       2352
#define SECTOR_FRAMES      588
#define SECTORS_PER_SECOND 75
#define PACKETS_PER_SECTOR 6
#define WINDOW_PACKETS     7
#define TAIL_SECTORS       75
#define LEAD_IN_FRAMES     150
#define STATUS_POLL_US     10000

extern const int16_t test_audio[];
extern const uint8_t test_audio_end[];

static const tusb_desc_endpoint_t *audio_endpoint;
static uint8_t rhport_in_use;
static uint8_t packet[PACKET_LENGTH];
static uint8_t reply[SLOTS * 4 + 8 > 40 ? SLOTS * 4 + 8 : 40];
static uint8_t status_packet[CHANGER_STATUS_PACKET];
static uint8_t sector[SECTOR_BYTES];

static uint8_t status = STATUS_READY, error;
static uint32_t position;
static bool status_armed, status_dirty, data_pending, configured;
static uint64_t status_polled_at;

static uint8_t current_slot;
static bool playing, window_has_sector;
static uint32_t play_lba, play_end, sectors_sent, frames_playing, audio_packets;

static uint32_t sample_count(void) {
    return (uint32_t)((test_audio_end - (const uint8_t *)test_audio) / sizeof(int16_t));
}

static uint32_t disc_sectors(void) {
    return (sample_count() + SECTOR_FRAMES - 1) / SECTOR_FRAMES + TAIL_SECTORS;
}

static bool disc_present(uint8_t slot) {
    return slot == 0;
}

static void put_be16(uint8_t *at, uint32_t value) {
    at[0] = (uint8_t)(value >> 8);
    at[1] = (uint8_t)value;
}

static void put_be32(uint8_t *at, uint32_t value) {
    put_be16(at, value >> 16);
    put_be16(at + 2, value);
}

static void put_msf(uint8_t *at, uint32_t lba) {
    uint32_t frames = lba + LEAD_IN_FRAMES;
    at[0] = 0;
    at[1] = (uint8_t)(frames / (60 * SECTORS_PER_SECOND));
    at[2] = (uint8_t)(frames / SECTORS_PER_SECOND % 60);
    at[3] = (uint8_t)(frames % SECTORS_PER_SECOND);
}

static void arm_status(void) {
    status_packet[0] = status;
    status_packet[1] = error;
    status_packet[2] = STATUS_COMPLETE;
    status_packet[3] = 0;
    put_be32(status_packet + 4, position);
    status_armed = usbd_edpt_xfer(rhport_in_use, CHANGER_EP_STATUS, status_packet, sizeof status_packet, false);
    status_dirty = false;
}

static void status_changed(void) {
    if (!configured) return;
    if (status_armed) status_dirty = true;
    else arm_status();
}

static void set_status(uint8_t new_status, uint8_t new_error) {
    status = new_status;
    error = new_error;
    status_changed();
}

static void send_reply(uint32_t length, uint32_t allocation) {
    if (length > allocation) length = allocation;
    data_pending = true;
    usbd_edpt_xfer(rhport_in_use, CHANGER_EP_DATA, reply, (uint16_t)length, false);
    set_status(STATUS_DATA, 0);
}

static void mechanism_status(uint32_t allocation) {
    memset(reply, 0, sizeof reply);
    reply[0] = current_slot & 0x1F;
    reply[1] = playing ? 0x20 : 0x00;
    reply[2] = (uint8_t)(position >> 16);
    put_be16(reply + 3, position);
    reply[5] = SLOTS;
    put_be16(reply + 6, SLOTS * 4);
    for (uint8_t slot = 0; slot < SLOTS; slot++) reply[8 + slot * 4] = disc_present(slot) ? 0x80 : 0x00;
    send_reply(8 + SLOTS * 4, allocation);
}

static void read_toc(uint32_t allocation) {
    memset(reply, 0, sizeof reply);
    put_be16(reply, 2 + 2 * 8);
    reply[2] = 1;
    reply[3] = 1;
    reply[5] = 0x10;
    reply[6] = 1;
    put_msf(reply + 8, 0);
    reply[13] = 0x10;
    reply[14] = 0xAA;
    put_msf(reply + 16, disc_sectors());
    send_reply(4 + 2 * 8, allocation);
}

static void fill_sector(uint32_t lba) {
    uint32_t first = lba * SECTOR_FRAMES, total = sample_count();
    for (uint32_t frame = 0; frame < SECTOR_FRAMES; frame++) {
        int16_t sample = first + frame < total ? test_audio[first + frame] : 0;
        uint8_t *at = sector + frame * 4;
        at[0] = at[2] = (uint8_t)sample;
        at[1] = at[3] = (uint8_t)((uint16_t)sample >> 8);
    }
}

static bool sector_due(void) {
    return sectors_sent < 1 + frames_playing * SECTORS_PER_SECOND / 1000;
}

static void arm_audio(void) {
    uint32_t index = audio_packets % WINDOW_PACKETS;
    if (index == 0) {
        window_has_sector = playing && sector_due();
        if (window_has_sector) fill_sector(play_lba);
    }
    if (!window_has_sector || index >= PACKETS_PER_SECTOR) {
        usbd_edpt_xfer(rhport_in_use, CHANGER_EP_AUDIO, NULL, 0, false);
        return;
    }
    usbd_edpt_xfer(rhport_in_use, CHANGER_EP_AUDIO, sector + index * CHANGER_AUDIO_PACKET, CHANGER_AUDIO_PACKET, false);
    if (index != PACKETS_PER_SECTOR - 1) return;
    position = play_lba++;
    sectors_sent++;
    if (play_lba > play_end) {
        playing = false;
        tud_sof_cb_enable(false);
    }
    status_changed();
}

static void start_play(uint32_t lba, uint32_t length) {
    if (!length) {
        set_status(STATUS_READY, 0);
        return;
    }
    play_lba = lba;
    play_end = lba + length - 1;
    position = lba;
    sectors_sent = 0;
    frames_playing = 0;
    audio_packets = 0;
    playing = true;
    tud_sof_cb_enable(true);
    diagnostics_reached(STAGE_STREAMING);
    usbd_edpt_iso_activate(rhport_in_use, audio_endpoint);
    arm_audio();
    set_status(STATUS_READY, 0);
}

static void stop_play(void) {
    playing = false;
    tud_sof_cb_enable(false);
    set_status(STATUS_READY, 0);
}

static void handle_packet(void) {
    diagnostics_reached(STAGE_COMMAND);
    switch (packet[0]) {
    case OP_TEST_UNIT_READY:
        if (disc_present(current_slot)) set_status(STATUS_READY, 0);
        else set_status(STATUS_ERROR, ERROR_NOT_READY);
        break;
    case OP_MECHANISM: mechanism_status((uint32_t)packet[8] << 8 | packet[9]); break;
    case OP_READ_TOC: read_toc((uint32_t)packet[7] << 8 | packet[8]); break;
    case OP_LOAD_UNLOAD:
        if (packet[8] < SLOTS && disc_present(packet[8])) {
            current_slot = packet[8];
            set_status(STATUS_READY, 0);
        } else {
            set_status(STATUS_ERROR, ERROR_NOT_READY);
        }
        break;
    case OP_READ_CD:
        start_play((uint32_t)packet[2] << 24 | (uint32_t)packet[3] << 16 | (uint32_t)packet[4] << 8 | packet[5],
                   (uint32_t)packet[6] << 16 | (uint32_t)packet[7] << 8 | packet[8]);
        break;
    case OP_STOP:
    case OP_VENDOR_RESET: stop_play(); break;
    default: set_status(STATUS_ERROR, ERROR_ILLEGAL); break;
    }
#if CFG_TUSB_DEBUG
    printf("ATAPI");
    for (uint32_t i = 0; i < PACKET_LENGTH; i++) printf(" %02x", packet[i]);
    printf(" -> status %02x error %02x\r\n", status, error);
#endif
}

static void changer_init(void) {
}

static void changer_reset(uint8_t rhport) {
    (void)rhport;
    configured = false;
    status_armed = status_dirty = data_pending = playing = false;
    status = STATUS_READY;
    error = 0;
    position = 0;
    current_slot = 0;
}

static uint16_t changer_open(uint8_t rhport, const tusb_desc_interface_t *interface, uint16_t max_length) {
    TU_VERIFY(interface->bInterfaceClass == TUSB_CLASS_VENDOR_SPECIFIC && interface->bInterfaceNumber == 0, 0);
    uint16_t length = sizeof(tusb_desc_interface_t) + interface->bNumEndpoints * sizeof(tusb_desc_endpoint_t);
    TU_VERIFY(length <= max_length, 0);
    const uint8_t *descriptor = tu_desc_next(interface);
    for (uint8_t i = 0; i < interface->bNumEndpoints; i++, descriptor = tu_desc_next(descriptor)) {
        const tusb_desc_endpoint_t *endpoint = (const tusb_desc_endpoint_t *)descriptor;
        TU_VERIFY(tu_desc_type(descriptor) == TUSB_DESC_ENDPOINT, 0);
        if (endpoint->bmAttributes.xfer == TUSB_XFER_ISOCHRONOUS) {
            TU_VERIFY(usbd_edpt_iso_alloc(rhport, endpoint->bEndpointAddress, tu_edpt_packet_size(endpoint)), 0);
            TU_VERIFY(usbd_edpt_iso_activate(rhport, endpoint), 0);
            audio_endpoint = endpoint;
        } else {
            TU_VERIFY(usbd_edpt_open(rhport, endpoint), 0);
        }
    }
    rhport_in_use = rhport;
    configured = true;
    diagnostics_reached(STAGE_CONFIGURED);
    arm_status();
    return length;
}

static bool changer_control(uint8_t rhport, uint8_t stage, const tusb_control_request_t *request) {
    if (request->bmRequestType_bit.type != TUSB_REQ_TYPE_CLASS || request->bRequest != REQUEST_PACKET) return false;
    if (request->bmRequestType_bit.direction != TUSB_DIR_OUT || request->wLength != PACKET_LENGTH) return false;
    if (stage == CONTROL_STAGE_SETUP) return tud_control_xfer(rhport, request, packet, PACKET_LENGTH);
    if (stage == CONTROL_STAGE_DATA) handle_packet();
    return true;
}

static bool changer_transfer(uint8_t rhport, uint8_t endpoint, xfer_result_t result, uint32_t length) {
    (void)rhport;
    (void)result;
    (void)length;
    switch (endpoint) {
    case CHANGER_EP_STATUS:
        status_armed = false;
        status_polled_at = time_us_64();
        if (status_dirty) arm_status();
        break;
    case CHANGER_EP_DATA:
        data_pending = false;
        diagnostics_reached(STAGE_REPLY);
        set_status(STATUS_READY, 0);
        break;
    case CHANGER_EP_AUDIO:
        audio_packets++;
        arm_audio();
        break;
    default: return false;
    }
    return true;
}

static const usbd_class_driver_t changer_driver = {
    .name = "CD changer",
    .init = changer_init,
    .reset = changer_reset,
    .open = changer_open,
    .control_xfer_cb = changer_control,
    .xfer_cb = changer_transfer,
};

const usbd_class_driver_t *usbd_app_driver_get_cb(uint8_t *driver_count) {
    *driver_count = 1;
    return &changer_driver;
}

void tud_event_hook_cb(uint8_t rhport, uint32_t eventid, bool in_isr) {
    (void)rhport;
    (void)in_isr;
    if (eventid == DCD_EVENT_BUS_RESET) diagnostics_reached(STAGE_BUS_RESET);
    if (eventid == DCD_EVENT_SETUP_RECEIVED) diagnostics_reached(STAGE_SETUP);
}

void tud_sof_cb(uint32_t frame_count) {
    (void)frame_count;
    if (playing) frames_playing++;
}

void changer_task(void) {
    if (!configured || status_armed || data_pending) return;
    if (time_us_64() - status_polled_at >= STATUS_POLL_US) arm_status();
}

bool changer_playing(void) {
    return playing;
}
