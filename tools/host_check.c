/* Drive the changer from a desktop over libusb as atapiusb.dll does: commands, status, optionally load a slot and wait for it, mechanism status, TOC, then play an audio disc and save the isochronous audio as a WAV, or read a data disc with READ(10) and save it as an ISO, listing its root directory. */
#include <libusb.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define VENDOR_ID      0x0508
#define PRODUCT_ID     0x9871
#define EP_DATA        0x81
#define EP_STATUS      0x82
#define EP_AUDIO       0x83
#define AUDIO_PACKET   392
#define WINDOW_PACKETS 7
#define SECTOR_PACKETS 6
#define SECTOR_BYTES   2352
#define LOAD_POLL_MS   25
#define DATA_SECTOR    2048
#define READ_SECTORS   16
#define CONTROL_DATA   0x40
#define PRIMARY_VOLUME 16
#define ROOT_RECORD    156
#define LOAD_TIMEOUT_MS 16000

static libusb_device_handle *device;

typedef struct {
    uint8_t status, error, complete;
    uint32_t lba;
} status_t;

static void fail(const char *what, int result) {
    fprintf(stderr, "%s: %s\n", what, result < 0 ? libusb_error_name(result) : "unexpected reply");
    exit(1);
}

static void command(const uint8_t *packet) {
    int result = libusb_control_transfer(device, 0x20, 0xF1, 0x00F0, 0, (uint8_t *)packet, 12, 1000);
    if (result != 12) fail("command", result);
}

static status_t read_status(void) {
    uint8_t buffer[8];
    int length = 0;
    int result = libusb_interrupt_transfer(device, EP_STATUS, buffer, sizeof buffer, &length, 6000);
    if (result < 0 || length != 8) fail("status", result);
    return (status_t){ buffer[0], buffer[1], buffer[2], (uint32_t)buffer[4] << 24 | (uint32_t)buffer[5] << 16 | (uint32_t)buffer[6] << 8 | buffer[7] };
}

static status_t test_unit_ready(void) {
    static const uint8_t packet[12] = { 0x00 };
    command(packet);
    return read_status();
}

static int data_command(const uint8_t *packet, uint8_t *reply, int capacity) {
    command(packet);
    status_t state;
    for (int tries = 0; !((state = read_status()).status & 0x08); tries++) {
        if (tries > 200) fail("waiting for DRQ", 0);
    }
    int length = 0;
    int result = libusb_bulk_transfer(device, EP_DATA, reply, capacity, &length, 5000);
    if (result < 0) fail("bulk reply", result);
    state = test_unit_ready();
    if (state.status & 0x08) fail("DRQ still set after the reply", 0);
    return length;
}

static double since(const struct timespec *start) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (double)(now.tv_sec - start->tv_sec) + (now.tv_nsec - start->tv_nsec) / 1e9;
}

static void load_slot(int slot) {
    uint8_t packet[12] = { 0xA6, 0, 0, 0, 0x03, 0, 0, 0, (uint8_t)(slot - 1) };
    struct timespec began;
    clock_gettime(CLOCK_MONOTONIC, &began);
    command(packet);
    status_t state = read_status();
    printf("LOAD slot %d: status %02x error %02x\n", slot, state.status, state.error);
    if (state.status & 0x01) fail("load refused", 0);
    while ((state.status & 0x80) || !(state.status & 0x40)) {
        if (since(&began) * 1000 > LOAD_TIMEOUT_MS) fail("load didn't finish", 0);
        struct timespec pause = { 0, LOAD_POLL_MS * 1000000L };
        nanosleep(&pause, NULL);
        state = test_unit_ready();
    }
    printf("slot %d ready after %.2f s\n", slot, since(&began));
}

static uint32_t msf_lba(const uint8_t *msf) {
    return (uint32_t)(msf[1] * 60 + msf[2]) * 75 + msf[3] - 150;
}

static uint8_t *audio;
static uint32_t audio_sectors, windows, empty_windows, misaligned_windows;
static bool window_done;

static void LIBUSB_CALL window_complete(struct libusb_transfer *transfer) {
    int full = 0;
    for (int i = 0; i < SECTOR_PACKETS; i++) {
        struct libusb_iso_packet_descriptor *packet = &transfer->iso_packet_desc[i];
        if (packet->status == LIBUSB_TRANSFER_COMPLETED && packet->actual_length == AUDIO_PACKET) full++;
    }
    windows++;
    if (full == SECTOR_PACKETS) {
        for (int i = 0; i < SECTOR_PACKETS; i++) memcpy(audio + (size_t)audio_sectors * SECTOR_BYTES + i * AUDIO_PACKET, libusb_get_iso_packet_buffer_simple(transfer, i), AUDIO_PACKET);
        audio_sectors++;
    } else if (full == 0) {
        empty_windows++;
    } else {
        misaligned_windows++;
    }
    window_done = true;
}

static void write_wav(const char *path, const uint8_t *samples, uint32_t bytes) {
    FILE *file = fopen(path, "wb");
    if (!file) fail(path, 0);
    uint8_t header[44] = { 'R', 'I', 'F', 'F', 0, 0, 0, 0, 'W', 'A', 'V', 'E', 'f', 'm', 't', ' ', 16, 0, 0, 0, 1, 0, 2, 0,
                           0x44, 0xAC, 0, 0, 0x10, 0xB1, 2, 0, 4, 0, 16, 0, 'd', 'a', 't', 'a' };
    uint32_t riff = bytes + 36;
    memcpy(header + 4, &riff, 4);
    memcpy(header + 40, &bytes, 4);
    fwrite(header, 1, sizeof header, file);
    fwrite(samples, 1, bytes, file);
    fclose(file);
}

static uint32_t le32(const uint8_t *at) {
    return (uint32_t)at[0] | (uint32_t)at[1] << 8 | (uint32_t)at[2] << 16 | (uint32_t)at[3] << 24;
}

static void list_root(const uint8_t *image, uint32_t sectors) {
    if (sectors <= PRIMARY_VOLUME || memcmp(image + PRIMARY_VOLUME * DATA_SECTOR + 1, "CD001", 5)) {
        printf("no ISO 9660 volume\n");
        return;
    }
    const uint8_t *root = image + PRIMARY_VOLUME * DATA_SECTOR + ROOT_RECORD;
    uint32_t extent = le32(root + 2), size = le32(root + 10);
    if (extent + (size + DATA_SECTOR - 1) / DATA_SECTOR > sectors) {
        printf("root directory past the end of the disc\n");
        return;
    }
    printf("volume %.32s, root directory:\n", (const char *)image + PRIMARY_VOLUME * DATA_SECTOR + 40);
    for (uint32_t offset = 0; offset < size;) {
        const uint8_t *record = image + extent * DATA_SECTOR + offset;
        if (!record[0]) {
            offset = (offset / DATA_SECTOR + 1) * DATA_SECTOR;
            continue;
        }
        if (!(record[25] & 0x02)) printf("  %.*s %u bytes\n", record[32], (const char *)record + 33, le32(record + 10));
        offset += record[0];
    }
}

static int read_data_disc(const char *output, uint32_t sectors) {
    uint8_t *image = calloc(sectors, DATA_SECTOR);
    struct timespec began;
    clock_gettime(CLOCK_MONOTONIC, &began);
    for (uint32_t lba = 0; lba < sectors; lba += READ_SECTORS) {
        uint32_t count = sectors - lba < READ_SECTORS ? sectors - lba : READ_SECTORS;
        uint8_t packet[12] = { 0x28, 0, (uint8_t)(lba >> 24), (uint8_t)(lba >> 16), (uint8_t)(lba >> 8), (uint8_t)lba, 0, (uint8_t)(count >> 8), (uint8_t)count };
        command(packet);
        int length = 0;
        int result = libusb_bulk_transfer(device, EP_DATA, image + (size_t)lba * DATA_SECTOR, (int)(count * DATA_SECTOR), &length, 3000);
        if (result < 0 || length != (int)(count * DATA_SECTOR)) fail("READ(10) data", result);
    }
    double seconds = since(&began);
    status_t state = test_unit_ready();
    printf("READ(10) %u sectors in %.2f s (%.0f KB/s): status %02x\n", sectors, seconds, sectors * 2.0 / seconds, state.status);
    list_root(image, sectors);
    FILE *file = fopen(output, "wb");
    if (!file) fail(output, 0);
    fwrite(image, DATA_SECTOR, sectors, file);
    fclose(file);
    printf("wrote %s\n", output);
    free(image);
    return 0;
}

int main(int argc, char **argv) {
    const char *output = argc > 1 ? argv[1] : "changer.wav";
    int slot = argc > 2 ? atoi(argv[2]) : 0;
    if (libusb_init(NULL) < 0) fail("libusb_init", 0);
    device = libusb_open_device_with_vid_pid(NULL, VENDOR_ID, PRODUCT_ID);
    if (!device) fail("no 0508:9871 device", 0);
    int result = libusb_claim_interface(device, 0);
    if (result < 0) fail("claim interface 0", result);

    status_t state = test_unit_ready();
    printf("TEST UNIT READY: status %02x error %02x complete %02x lba %u\n", state.status, state.error, state.complete, state.lba);
    if (slot) load_slot(slot);

    uint8_t reply[4096];
    static const uint8_t mechanism[12] = { 0xBD, 0, 0, 0, 0, 0, 0, 0, 0, 136 };
    int length = data_command(mechanism, reply, sizeof reply);
    printf("MECHANISM STATUS: %d bytes, state %d, current slot %d, %d slots, discs in", length, reply[0] >> 5 & 3, (reply[0] & 0x1F) + 1, reply[5]);
    for (int index = 0; index < reply[5] && 8 + index * 4 < length; index++) {
        if (reply[8 + index * 4] & 0x80) printf(" %d", index + 1);
    }
    printf("\n");

    static const uint8_t toc[12] = { 0x43, 0x02, 0, 0, 0, 0, 0, 0x10, 0x00 };
    length = data_command(toc, reply, sizeof reply);
    printf("READ TOC: %d bytes, tracks %d-%d\n", length, reply[2], reply[3]);
    uint32_t start = 0, lead_out = 0;
    bool data = false;
    for (int offset = 4; offset + 8 <= length; offset += 8) {
        uint32_t lba = msf_lba(reply + offset + 4);
        printf("  track %02x control %02x at %02d:%02d:%02d (LBA %u)\n", reply[offset + 2], reply[offset + 1], reply[offset + 5], reply[offset + 6], reply[offset + 7], lba);
        if (reply[offset + 2] == 1) {
            start = lba;
            data = reply[offset + 1] & CONTROL_DATA;
        }
        if (reply[offset + 2] == 0xAA) lead_out = lba;
    }
    uint32_t sectors = lead_out - start;
    if (data) {
        result = read_data_disc(output, sectors);
        libusb_release_interface(device, 0);
        libusb_close(device);
        libusb_exit(NULL);
        return result;
    }

    audio = calloc(sectors, SECTOR_BYTES);
    uint8_t play[12] = { 0xBE, 0x04, (uint8_t)(start >> 24), (uint8_t)(start >> 16), (uint8_t)(start >> 8), (uint8_t)start,
                         (uint8_t)(sectors >> 16), (uint8_t)(sectors >> 8), (uint8_t)sectors, 0x10 };
    command(play);
    state = read_status();
    printf("READ CD %u sectors from LBA %u: status %02x\n", sectors, start, state.status);

    struct libusb_transfer *transfer = libusb_alloc_transfer(WINDOW_PACKETS);
    uint8_t *window = malloc(WINDOW_PACKETS * AUDIO_PACKET);
    struct timespec began, ended;
    clock_gettime(CLOCK_MONOTONIC, &began);
    while (audio_sectors < sectors && windows < sectors * 4) {
        libusb_fill_iso_transfer(transfer, device, EP_AUDIO, window, WINDOW_PACKETS * AUDIO_PACKET, WINDOW_PACKETS, window_complete, NULL, 500);
        libusb_set_iso_packet_lengths(transfer, AUDIO_PACKET);
        window_done = false;
        result = libusb_submit_transfer(transfer);
        if (result < 0) fail("submit audio window", result);
        while (!window_done) libusb_handle_events(NULL);
    }
    clock_gettime(CLOCK_MONOTONIC, &ended);
    double seconds = (double)(ended.tv_sec - began.tv_sec) + (ended.tv_nsec - began.tv_nsec) / 1e9;
    state = read_status();
    printf("streamed %u of %u sectors in %.2f s (%.1f sectors/s): %u windows, %u empty, %u misaligned; status %02x lba %u\n",
           audio_sectors, sectors, seconds, audio_sectors / seconds, windows, empty_windows, misaligned_windows, state.status, state.lba);

    static const uint8_t stop[12] = { 0x4E };
    command(stop);
    state = read_status();
    printf("STOP: status %02x\n", state.status);

    write_wav(output, audio, audio_sectors * SECTOR_BYTES);
    printf("wrote %s\n", output);
    libusb_free_transfer(transfer);
    libusb_release_interface(device, 0);
    libusb_close(device);
    libusb_exit(NULL);
    return audio_sectors == sectors ? 0 : 1;
}
