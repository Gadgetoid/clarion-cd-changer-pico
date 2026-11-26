/* Run the USB stack and the changer, blinking the furthest stage reached on the LED and lighting it while audio plays. */
#include "pico/stdlib.h"
#include "tusb.h"

#include "changer.h"
#include "diagnostics.h"

int main(void) {
#if CFG_TUSB_DEBUG
    stdio_init_all();
#endif
    diagnostics_init();
    tusb_rhport_init_t device = { .role = TUSB_ROLE_DEVICE, .speed = TUSB_SPEED_FULL };
    tusb_init(0, &device);
    while (true) {
        tud_task();
        changer_task();
        diagnostics_task(changer_playing());
    }
}
