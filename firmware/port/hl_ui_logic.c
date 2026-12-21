/* HomeLink-616 P6: status-LED colours + button classification, ported from upstream Muse gadget SDK
 * esp32/main/led_status.c (led_task, PWM RGB backend, CONFIG_HOMEHUB_VOICE off) and esp32/main/button.c
 * (button_task, CONFIG_HOMEHUB_VOICE off), commit in muse/UPSTREAM_COMMIT. See hl_ui_logic.h. */
#include "hl_ui_logic.h"

/* Upstream led_status.c colour table, verbatim values (LEDC 8-bit duty). */
static const hl_rgb_t COLOR_OFF        = {0,   0,   0};
static const hl_rgb_t COLOR_DIM_ORANGE = {12,  4,   0};
static const hl_rgb_t COLOR_ORANGE     = {80,  25,  0};
static const hl_rgb_t COLOR_BLUE       = {0,   0,   80};
static const hl_rgb_t COLOR_YELLOW     = {80,  50,  0};
static const hl_rgb_t COLOR_GREEN      = {0,   80,  0};
static const hl_rgb_t COLOR_RED        = {80,  0,   0};
static const hl_rgb_t COLOR_PURPLE     = {60,  0,   60};

/* upstream led_hw_set_dimmed(): float multiply, truncated by the uint8_t conversion */
static hl_rgb_t dimmed(hl_rgb_t c, float level) {
    return (hl_rgb_t){c.r * level, c.g * level, c.b * level};
}

/* upstream breathe(c, period_ms): levels 0/30..29/30 then 30/30..1/30, each held step_ms = period/60 (int). */
static hl_rgb_t breathe(hl_rgb_t c, int period_ms, uint32_t ms) {
    int steps = 30;
    int step_ms = period_ms / (steps * 2);
    uint32_t k = (ms / (uint32_t)step_ms) % (uint32_t)(steps * 2);
    if (k < (uint32_t)steps) return dimmed(c, (float)(int)k / steps);
    return dimmed(c, (float)(int)(steps * 2 - k) / steps);
}

/* upstream blink(c, on_ms, off_ms): on first, then off. */
static hl_rgb_t blink(hl_rgb_t c, int on_ms, int off_ms, uint32_t ms) {
    return (ms % (uint32_t)(on_ms + off_ms)) < (uint32_t)on_ms ? c : COLOR_OFF;
}

hl_rgb_t hl_led_color_at(led_state_t state, uint32_t ms) {
    switch (state) {
        case LED_STATE_BOOT:                    return COLOR_ORANGE;
        case LED_STATE_SETUP_IDLE:              return COLOR_DIM_ORANGE;
        case LED_STATE_BLE_ADVERTISING:         return breathe(COLOR_ORANGE, 2000, ms);
        case LED_STATE_BLE_CONNECTED:           return COLOR_ORANGE;
        case LED_STATE_PAIRING_CONFIRM_REQUIRED: return breathe(COLOR_BLUE, 2000, ms);
        case LED_STATE_WIFI_CONNECTING:
        case LED_STATE_WIFI_CONNECTED:          return COLOR_BLUE;
        case LED_STATE_AUTH_OK:
        case LED_STATE_VM_OK:                   return COLOR_BLUE;
        case LED_STATE_WS_CONNECTED:            return COLOR_GREEN; /* led_hw_set_connected() */
        case LED_STATE_VM_SWITCHING:            return blink(COLOR_YELLOW, 150, 150, ms);
        case LED_STATE_WS_DISCONNECTED:         return blink(COLOR_YELLOW, 500, 500, ms);
        case LED_STATE_UNPAIRED:                return COLOR_PURPLE;
        case LED_STATE_ERROR:                   return blink(COLOR_RED, 200, 200, ms);
        /* SYNC 093f5309: device-key session failures (upstream led_status.c led_task). Only reachable with
         * CONFIG_HOMEHUB_DEVICE_KEY_AUTH, which is off in this build; mapped anyway so the table stays complete. */
        case LED_STATE_DEVICE_RELINK_NEEDED:    return blink(COLOR_PURPLE, 500, 500, ms);
        case LED_STATE_DEVICE_WAITING_UNLOCK:   return breathe(COLOR_YELLOW, 3000, ms);
        case LED_STATE_DEVICE_REJECTED:         return blink(COLOR_RED, 1000, 1000, ms);
        case LED_STATE_DEVICE_AUTH_UNAVAILABLE: return blink(COLOR_YELLOW, 150, 850, ms);
        case LED_STATE_VM_PROOF_MISMATCH: {     /* two red flashes, then a pause: 150 on/150 off, 150 on/850 off */
            uint32_t t = ms % 1300u;
            return (t < 150u || (t >= 300u && t < 450u)) ? COLOR_RED : COLOR_OFF;
        }
        case LED_STATE_ATTESTATION_FAILED: {    /* three red flashes, then a pause */
            uint32_t t = ms % 1600u;
            return (t < 150u || (t >= 300u && t < 450u) || (t >= 600u && t < 750u)) ? COLOR_RED : COLOR_OFF;
        }
    }
    return COLOR_OFF; /* upstream switch has no default: an unknown state keeps the last colour; we go dark */
}

/* upstream button_task loop body (voice claim path removed; CONFIG_HOMEHUB_VOICE is off on HomeLink). */
hl_btn_event_t hl_button_step(hl_button_t *b, bool pressed, int64_t now_us) {
    hl_btn_event_t ev = HL_BTN_NONE;

    if (pressed && !b->was_pressed) {
        b->press_start = now_us;
        b->press_after = b->up_at;
        b->fired = false;
    } else if (pressed && !b->fired) {
        int64_t held_ms = (now_us - b->press_start) / 1000;
        if (held_ms >= HL_BTN_LONG_PRESS_MS) {
            ev = HL_BTN_LONG;
            b->fired = true;
            b->click_count = 0;
        }
    } else if (!pressed && b->was_pressed && !b->fired) {
        int64_t held_ms = (now_us - b->press_start) / 1000;
        if (held_ms >= 50 && held_ms <= HL_BTN_SHORT_PRESS_MAX_MS) {
            if (b->click_count++ == 0) b->pressed_after_us = b->press_after;
            b->last_release = now_us;
        }
    }

    if (!pressed && b->click_count > 0) {
        int64_t since_release = (now_us - b->last_release) / 1000;
        if (since_release >= HL_BTN_DOUBLE_CLICK_MS) {
            ev = b->click_count >= 2 ? HL_BTN_DOUBLE : HL_BTN_SHORT;
            b->click_count = 0;
        }
    }

    if (!pressed) b->up_at = now_us;
    b->was_pressed = pressed;
    return ev;
}
