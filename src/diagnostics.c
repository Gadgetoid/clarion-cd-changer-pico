#include "pico/stdlib.h"
#include "hardware/structs/usb.h"
#ifdef CYW43_WL_GPIO_LED_PIN
#include "pico/cyw43_arch.h"
#endif

#include "diagnostics.h"

#define BLINK_US 200000
#define PAUSE_US 1500000

static volatile enum diagnostic_stage furthest_stage = STAGE_POWERED;
static bool led_available, led_lit;
static bool frame_seen;
static uint32_t first_frame;

static void set_led(bool lit) {
    if (!led_available || lit == led_lit) return;
    led_lit = lit;
#ifdef CYW43_WL_GPIO_LED_PIN
    cyw43_arch_gpio_put(CYW43_WL_GPIO_LED_PIN, lit);
#elif defined(PICO_DEFAULT_LED_PIN)
    gpio_put(PICO_DEFAULT_LED_PIN, lit);
#endif
}

void diagnostics_init(void) {
#ifdef CYW43_WL_GPIO_LED_PIN
    led_available = cyw43_arch_init() == 0;
#elif defined(PICO_DEFAULT_LED_PIN)
    gpio_init(PICO_DEFAULT_LED_PIN);
    gpio_set_dir(PICO_DEFAULT_LED_PIN, GPIO_OUT);
    led_available = true;
#endif
}

void diagnostics_reached(enum diagnostic_stage stage) {
    if (stage > furthest_stage) furthest_stage = stage;
}

static void watch_frames(void) {
    uint32_t frame = usb_hw->sof_rd & USB_SOF_RD_BITS;
    if (!frame_seen) {
        frame_seen = true;
        first_frame = frame;
    } else if (frame != first_frame) {
        diagnostics_reached(STAGE_FRAMES);
    }
}

void diagnostics_task(bool playing) {
    watch_frames();
    if (playing) {
        set_led(true);
        return;
    }
    uint64_t blinking_us = (uint64_t)furthest_stage * 2 * BLINK_US;
    uint64_t position_us = time_us_64() % (blinking_us + PAUSE_US);
    set_led(position_us < blinking_us && (position_us / BLINK_US) % 2 == 0);
}
