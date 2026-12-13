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
} hl_button_t;

/* One poll. Upstream polls every 50 ms; HomeLink's UI task polls every 20 ms (timings are time-based). */
hl_btn_event_t hl_button_step(hl_button_t *b, bool pressed, int64_t now_us);

#define HL_BTN_LONG_PRESS_MS      5000 /* upstream LONG_PRESS_MS */
#define HL_BTN_SHORT_PRESS_MAX_MS 1000 /* upstream SHORT_PRESS_MAX_MS */
#define HL_BTN_DOUBLE_CLICK_MS    400  /* upstream DOUBLE_CLICK_MS */

/* HomeLink only (not upstream): the long press is committed when the button is RELEASED, and dropped when it is
 * still held HL_BTN_LONG_ABANDON_MS after the press began. SW1 shares GPIO36 with the BOOT strap, and on the CH340X
 * board the serial control lines (DTR on, RTS off) drive that pin high too: a terminal holding it must not erase the
 * setup. hl_button_step() stays the upstream classification; this gate sits behind its HL_BTN_LONG event. */
#define HL_BTN_LONG_ABANDON_MS 30000

typedef enum {
    HL_LONG_NONE = 0,
    HL_LONG_ARMED,  /* 5 s reached: show the reset colour, nothing erased yet */
    HL_LONG_COMMIT, /* released in time: run the long-press action */
    HL_LONG_CANCEL, /* still held at HL_BTN_LONG_ABANDON_MS: forget it */
} hl_long_ev_t;

typedef struct {
    bool armed;
    int64_t press_start; /* us */
} hl_long_gate_t;

/* Call once per poll, after hl_button_step() on the same sample (ev = its return value, b = its state). */
hl_long_ev_t hl_long_gate_step(hl_long_gate_t *g, const hl_button_t *b, hl_btn_event_t ev, bool pressed, int64_t now_us);

/* Colour shown while armed (the colour the board shows after the reset: upstream "unpaired" purple). */
hl_rgb_t hl_long_armed_color(void);
