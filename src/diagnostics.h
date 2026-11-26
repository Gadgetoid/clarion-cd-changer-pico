#ifndef DIAGNOSTICS_H
#define DIAGNOSTICS_H

#include <stdbool.h>

enum diagnostic_stage {
    STAGE_POWERED = 1,
    STAGE_BUS_RESET,
    STAGE_FRAMES,
    STAGE_SETUP,
    STAGE_DEVICE_DESCRIPTOR,
    STAGE_CONFIG_DESCRIPTOR,
    STAGE_CONFIGURED,
    STAGE_COMMAND,
    STAGE_REPLY,
    STAGE_STREAMING,
};

void diagnostics_init(void);
void diagnostics_reached(enum diagnostic_stage stage);
void diagnostics_task(bool playing);

#endif
