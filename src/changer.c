/* Answer atapiusb.dll as its CD changer: ATAPI packets in class request 0xF1, ATA-style status on the interrupt endpoint, replies on bulk, and CD-DA from flash on the isochronous endpoint at 75 sectors a second. Discs come from the table CMake builds from CHANGER_DISCS, and loading one takes LOAD_US, as a mechanism would. A data disc is an ISO 9660 image read with READ(10) over bulk; its TOC control byte has bit 6 set, which is what the Joyride's atapiusb.dll checks. */
#include <stdio.h>
#include <string.h>

#include "pico/time.h"
#include "tusb.h"
#include "device/dcd.h"
#include "device/usbd_pvt.h"

#include "changer.h"
#include "diagnostics.h"
#include "discs.h"

#define REQUEST_PACKET   0xF1
#define PACKET_LENGTH    12

#define STATUS_BUSY      0x80
#define STATUS_READY     0x50
#define STATUS_DATA      0x58
#define STATUS_ERROR     0x51
#define STATUS_COMPLETE  0x5A
#define ERROR_NOT_READY  0x24
#define ERROR_ILLEGAL    0x54

#define OP_TEST_UNIT_READY 0x00
#define OP_PREVENT_ALLOW   0x1E
#define OP_READ_10         0x28
#define OP_READ_TOC        0x43
#define OP_STOP            0x4E
#define OP_LOAD_UNLOAD     0xA6
#define OP_MECHANISM       0xBD
#define OP_READ_CD         0xBE
#define OP_VENDOR_RESET    0xFF

#define MAX_TRACKS         8
#define DATA_SECTOR_BYTES  2048
#define MAX_READ_SECTORS   16
#define CONTROL_AUDIO      0x10
#define CONTROL_DATA       0x41
#define TOC_ENTRY          8
#define CHANGER_LOADING    0x20
#define MECHANISM_PLAYING  0x20
#define LOAD_US            1500000
#define SECTOR_BYTES       2352
#define SECTOR_FRAMES      588
#define SECTORS_PER_SECOND 75
#define PACKETS_PER_SECTOR 6
#define WINDOW_PACKETS     7
#define TAIL_SECTORS       75
#define LEAD_IN_FRAMES     150
#define STATUS_POLL_US     10000

static const tusb_desc_endpoint_t *audio_endpoint;
static uint8_t rhport_in_use;
static uint8_t packet[PACKET_LENGTH];
static uint8_t reply[4 + TOC_ENTRY * (MAX_TRACKS + 1)];
static uint8_t status_packet[CHANGER_STATUS_PACKET];
static uint8_t sector[SECTOR_BYTES];

static uint8_t status = STATUS_READY, error;
static uint32_t position;
static bool status_armed, status_dirty, data_pending, configured;
static uint64_t status_polled_at;

static uint8_t current_slot, loading_slot;
static bool loading;
static uint64_t loaded_at;
static bool playing, window_has_sector;
static uint32_t play_lba, play_end, sectors_sent, frames_playing, audio_packets;

static bool disc_present(uint8_t slot) {
    return slot < CHANGER_SLOTS && changer_discs[slot].track_count > 0;
}

static bool data_disc(void) {
    return changer_discs[current_slot].data;
}

static uint8_t track_count(void) {
    return changer_discs[current_slot].track_count;
}

static const struct changer_track *track(uint8_t number) {
    return &changer_tracks[changer_discs[current_slot].first_track + number];
}

static uint32_t track_samples(uint8_t number) {
    return (uint32_t)((track(number)->end - (const uint8_t *)track(number)->samples) / sizeof(int16_t));
}

static uint32_t track_start(uint8_t number) {
    uint32_t lba = 0;
    for (uint8_t earlier = 0; earlier < number; earlier++) {
        lba += (track_samples(earlier) + SECTOR_FRAMES - 1) / SECTOR_FRAMES + TAIL_SECTORS;
    }
    return lba;
}

static uint32_t data_sectors(void) {
    const struct changer_track *image = track(0);
    return (uint32_t)(image->end - (const uint8_t *)image->samples + DATA_SECTOR_BYTES - 1) / DATA_SECTOR_BYTES;
}

static uint32_t disc_sectors(void) {
    return data_disc() ? data_sectors() : track_start(track_count());
}

static uint8_t first_loaded_slot(void) {
    for (uint8_t slot = 0; slot < CHANGER_SLOTS; slot++) {
        if (disc_present(slot)) return slot;
    }
    return 0;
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

static void send_data(const uint8_t *data, uint32_t length) {
    data_pending = true;
    usbd_edpt_xfer(rhport_in_use, CHANGER_EP_DATA, (uint8_t *)data, (uint16_t)length, false);
    set_status(STATUS_DATA, 0);
}

static void send_reply(uint32_t length, uint32_t allocation) {
    send_data(reply, length > allocation ? allocation : length);
}

static void mechanism_status(uint32_t allocation) {
    memset(reply, 0, sizeof reply);
    reply[0] = (current_slot & 0x1F) | (loading ? CHANGER_LOADING : 0);
    reply[1] = playing ? MECHANISM_PLAYING : 0x00;
    reply[2] = (uint8_t)(position >> 16);
    put_be16(reply + 3, position);
    reply[5] = CHANGER_SLOTS;
    put_be16(reply + 6, CHANGER_SLOTS * 4);
    for (uint8_t slot = 0; slot < CHANGER_SLOTS; slot++) reply[8 + slot * 4] = disc_present(slot) ? 0x80 : 0x00;
    send_reply(8 + CHANGER_SLOTS * 4, allocation);
}

static void toc_entry(uint8_t *at, uint8_t number, uint32_t lba) {
    at[1] = data_disc() && number != 0xAA ? CONTROL_DATA : CONTROL_AUDIO;
    at[2] = number;
    put_msf(at + 4, lba);
}

static void read_toc(uint32_t allocation) {
    uint8_t tracks = track_count();
    memset(reply, 0, sizeof reply);
    put_be16(reply, 2 + (tracks + 1) * TOC_ENTRY);
    reply[2] = 1;
    reply[3] = tracks;
    for (uint8_t number = 0; number < tracks; number++) toc_entry(reply + 4 + number * TOC_ENTRY, number + 1, track_start(number));
    toc_entry(reply + 4 + tracks * TOC_ENTRY, 0xAA, disc_sectors());
    send_reply(4 + (tracks + 1) * TOC_ENTRY, allocation);
}

static void fill_sector(uint32_t lba) {
    uint8_t number = 0;
    while (number + 1 < track_count() && lba >= track_start(number + 1)) number++;
    const int16_t *samples = track(number)->samples;
    uint32_t first = (lba - track_start(number)) * SECTOR_FRAMES, total = track_samples(number);
    for (uint32_t frame = 0; frame < SECTOR_FRAMES; frame++) {
        int16_t sample = first + frame < total ? samples[first + frame] : 0;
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

static void read_data(uint32_t lba, uint32_t count) {
    if (!data_disc() || count > MAX_READ_SECTORS || lba + count > data_sectors()) {
        set_status(STATUS_ERROR, ERROR_ILLEGAL);
        return;
    }
    if (!count) {
        set_status(STATUS_READY, 0);
        return;
    }
    send_data((const uint8_t *)track(0)->samples + lba * DATA_SECTOR_BYTES, count * DATA_SECTOR_BYTES);
}

static void start_play(uint32_t lba, uint32_t length) {
    if (data_disc()) {
        set_status(STATUS_ERROR, ERROR_ILLEGAL);
        return;
    }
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

static void start_load(uint8_t slot) {
    if (!disc_present(slot)) {
#if CFG_TUSB_DEBUG
        printf("Slot %u is empty\r\n", slot + 1);
#endif
        set_status(STATUS_ERROR, ERROR_NOT_READY);
        return;
    }
    if (playing) stop_play();
    loading_slot = slot;
    loading = true;
    loaded_at = time_us_64() + LOAD_US;
    set_status(STATUS_BUSY, 0);
}

static void finish_load(void) {
    loading = false;
    current_slot = loading_slot;
    position = 0;
#if CFG_TUSB_DEBUG
    if (data_disc()) printf("Slot %u loaded, data disc, %lu sectors\r\n", current_slot + 1, (unsigned long)data_sectors());
    else printf("Slot %u loaded, %u tracks\r\n", current_slot + 1, track_count());
#endif
    set_status(STATUS_READY, 0);
}

static void handle_packet(void) {
    diagnostics_reached(STAGE_COMMAND);
    if (loading && packet[0] != OP_MECHANISM) {
        set_status(STATUS_BUSY, 0);
        return;
    }
    switch (packet[0]) {
    case OP_TEST_UNIT_READY:
        if (disc_present(current_slot)) set_status(STATUS_READY, 0);
        else set_status(STATUS_ERROR, ERROR_NOT_READY);
        break;
    case OP_MECHANISM: mechanism_status((uint32_t)packet[8] << 8 | packet[9]); break;
    case OP_READ_TOC: read_toc((uint32_t)packet[7] << 8 | packet[8]); break;
    case OP_LOAD_UNLOAD: start_load(packet[8]); break;
    case OP_PREVENT_ALLOW: set_status(STATUS_READY, 0); break;
    case OP_READ_10:
        read_data((uint32_t)packet[2] << 24 | (uint32_t)packet[3] << 16 | (uint32_t)packet[4] << 8 | packet[5],
                  (uint32_t)packet[7] << 8 | packet[8]);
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
    status_armed = status_dirty = data_pending = playing = loading = false;
    status = STATUS_READY;
    error = 0;
    position = 0;
    current_slot = first_loaded_slot();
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
    if (loading && time_us_64() >= loaded_at) finish_load();
    if (!configured || status_armed || data_pending) return;
    if (time_us_64() - status_polled_at >= STATUS_POLL_US) arm_status();
}

bool changer_playing(void) {
    return playing;
}
