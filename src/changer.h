#ifndef CHANGER_H
#define CHANGER_H

#include <stdbool.h>
#include <stdint.h>

#define CHANGER_VENDOR_ID      0x0508
#define CHANGER_PRODUCT_ID     0x9871
#define CHANGER_EP_DATA        0x81
#define CHANGER_EP_STATUS      0x82
#define CHANGER_EP_AUDIO       0x83
#define CHANGER_DATA_PACKET    64
#define CHANGER_STATUS_PACKET  8
#define CHANGER_AUDIO_PACKET   392

void changer_task(void);
bool changer_playing(void);

#endif
