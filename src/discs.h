#ifndef DISCS_H
#define DISCS_H

#include <stdint.h>

#define CHANGER_SLOTS 6

struct changer_track {
    const int16_t *samples;
    const uint8_t *end;
};

struct changer_disc {
    uint8_t first_track;
    uint8_t track_count;
    uint8_t data;
};

extern const struct changer_track changer_tracks[];
extern const struct changer_disc changer_discs[CHANGER_SLOTS];

#endif
