/* HomeLink-616 P6: pure status-LED colour and button classification logic (no SDK, host-testable).
 *
 * hl_led_color_at() returns exactly what upstream led_status.c's led_task (PWM RGB backend, no voice) drives
 * for `state`, `ms` milliseconds after the state was entered. hl_button_step() is upstream button.c's
 * button_task loop body (no voice claim) as a step function; the caller passes the PRESSED level, so board
 * polarity (HomeLink: pressed = 1, upstream: pressed = 0) stays outside. Upstream constants are kept verbatim.
 * Equivalence with the upstream sources is checked on the host: tests_host/ui_p6/.
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "led_status.h"

typedef struct {
    uint8_t r, g, b;
} hl_rgb_t;

hl_rgb_t hl_led_color_at(led_state_t state, uint32_t ms);

typedef enum {
    HL_BTN_NONE = 0,
    HL_BTN_SHORT,
    HL_BTN_DOUBLE,
    HL_BTN_LONG,
} hl_btn_event_t;

typedef struct {
    bool was_pressed;
    bool fired;
    int64_t press_start;  /* us */
    int click_count;
    int64_t last_release; /* us */
    /* SYNC 14aa2e13 (#453), as upstream button.c: */
    int64_t up_at;            /* the last poll that saw the button up */
    int64_t press_after;      /* ... before the current press */
    int64_t pressed_after_us; /* the reported short press began after this (button_pressed_after_us()) */
} hl_button_t;

/* One poll. Upstream polls every 50 ms; HomeLink's UI task polls every 20 ms (timings are time-based). */
hl_btn_event_t hl_button_step(hl_button_t *b, bool pressed, int64_t now_us);

#define HL_BTN_LONG_PRESS_MS      5000 /* upstream LONG_PRESS_MS */
#define HL_BTN_SHORT_PRESS_MAX_MS 1000 /* upstream SHORT_PRESS_MAX_MS */
#define HL_BTN_DOUBLE_CLICK_MS    400  /* upstream DOUBLE_CLICK_MS */
