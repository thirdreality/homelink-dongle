/* HomeLink-616 P6: upstream led_status.h + button.h on one UI task.
 *
 * Upstream runs a 3 KB LED task and a 4 KB button task. OCRAM (the only heap for task stacks) has ~14 KB free
 * with the Noise session up, so HomeLink runs both in ONE task `hl_ui` (4 KB, replacing the old hl_btn 4 KB and
 * hl_key 2 KB tasks): every 20 ms it classifies the button (hl_button_step = upstream button_task logic) and
 * writes the colour for the current state (hl_led_color_at = upstream led_task output, checked per ms on the
 * host: tests_host/ui_p6). Button callbacks run on this task, like upstream's button task; a long-press setup
 * reset therefore freezes the LED on its last frame until the reboot.
 *
 * Long press (0.9.0-rc2, differs from upstream): at 5 s the LED turns purple and nothing is erased; the reset runs
 * when the button is released; still held at 30 s = ignored (hl_long_gate_step, reason in hl_ui_logic.h).
 *
 * Differences from upstream (design: HOMELINK_P6_LED_BUTTON_DESIGN_20261104.md): state changes apply at the
 * next 20 ms tick (upstream finishes a 2 s breathe first); 20 ms sampling (breathe steps up to 20 ms late).
 *
 * Test-only shell (remove for production): `led` status, `led auto`, `led r|g|b|all|off [on|off]`,
 * `led rgb R G B`, `led state N`, `key`.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "FreeRTOS.h"
#include "task.h"
#include "shell.h"
#include "bflb_mtimer.h"

#include "led_status.h"
#include "button.h"
#include "hl_ui_logic.h"
#include "hl_ui.h"
#include "board_homelink.h"

#define HL_UI_TICK_MS     20
#define HL_UI_STACK_BYTES 4096

static TaskHandle_t s_task;
static volatile led_state_t s_state = LED_STATE_BOOT;
static volatile uint32_t s_state_since_ms;
static volatile bool s_manual;            /* test override: `led r|g|b|all|off|rgb` */
static volatile hl_rgb_t s_manual_rgb;
static button_cb s_short_cb, s_double_cb, s_long_cb;
static volatile uint32_t s_n_short, s_n_double, s_n_long, s_n_edges;
static volatile uint32_t s_n_long_armed, s_n_long_ignored;

static uint32_t now_ms(void) { return (uint32_t)(bflb_mtimer_get_time_us() / 1000); }

static void ui_task(void *arg) {
    (void)arg;
    hl_button_t btn;
    memset(&btn, 0, sizeof(btn));
    hl_long_gate_t gate;
    memset(&gate, 0, sizeof(gate));
    hl_rgb_t shown = {0, 0, 0};
    bool first = true, last_level = hl_key_pressed();
    for (;;) {
        bool pressed = hl_key_pressed();
        if (pressed != last_level) { s_n_edges++; last_level = pressed; }
        int64_t now_us = (int64_t)bflb_mtimer_get_time_us();
        hl_btn_event_t ev = hl_button_step(&btn, pressed, now_us);
        switch (hl_long_gate_step(&gate, &btn, ev, pressed, now_us)) {
            case HL_LONG_ARMED:
                s_n_long_armed++;
                printf("[p6] button: held %d s - release to reset setup (ignored if still held at %d s)\r\n",
                       HL_BTN_LONG_PRESS_MS / 1000, HL_BTN_LONG_ABANDON_MS / 1000);
                break;
            case HL_LONG_COMMIT:
                s_n_long++;
                printf("[p6] button: long press released after %ld ms\r\n", (long)((now_us - gate.press_start) / 1000));
                if (s_long_cb) s_long_cb();
                break;
            case HL_LONG_CANCEL:
                s_n_long_ignored++;
                printf("[p6] button: still held at %d s - long press ignored (serial DTR without RTS also holds this pin)\r\n",
                       HL_BTN_LONG_ABANDON_MS / 1000);
                break;
            default:
                break;
        }
        switch (ev) {
            case HL_BTN_SHORT:
                s_n_short++;
                printf("[p6] button: short press\r\n");
                if (s_short_cb) s_short_cb();
                break;
            case HL_BTN_DOUBLE:
                s_n_double++;
                printf("[p6] button: double press\r\n");
                if (s_double_cb) s_double_cb();
                break;
            default: /* HL_BTN_LONG is handled by the gate above */
                break;
        }

        hl_rgb_t c;
        taskENTER_CRITICAL();
        bool manual = s_manual;
        led_state_t st = s_state;
        uint32_t since = s_state_since_ms;
        c = manual ? (hl_rgb_t){s_manual_rgb.r, s_manual_rgb.g, s_manual_rgb.b} : (hl_rgb_t){0, 0, 0};
        taskEXIT_CRITICAL();
        if (!manual) c = gate.armed ? hl_long_armed_color() : hl_led_color_at(st, now_ms() - since);
        if (first || memcmp(&c, &shown, sizeof(c)) != 0) {
            hl_led_pwm(c.r, c.g, c.b);
            shown = c;
            first = false;
        }
        vTaskDelay(pdMS_TO_TICKS(HL_UI_TICK_MS));
    }
}

static bool ui_start(void) {
    if (s_task) return true;
    if (xTaskCreate(ui_task, "hl_ui", HL_UI_STACK_BYTES / sizeof(StackType_t), NULL, 3, &s_task) != pdPASS) {
        s_task = NULL;
        printf("[p6] hl_ui task create failed\r\n");
        return false;
    }
    return true;
}

static void set_state_locked(led_state_t state) {
    if (state != s_state) {
        s_state = state;
        s_state_since_ms = now_ms();
    }
}

/* ---- upstream led_status.h ---- */
bool led_status_init(void) {
    s_state_since_ms = now_ms();
    return ui_start();
}

void led_status_set_state(led_state_t state) {
    taskENTER_CRITICAL();
    set_state_locked(state);
    taskEXIT_CRITICAL();
}

void led_status_set_title(const char *title) { (void)title; }

/* A state that means "still connecting" must not overwrite WS_CONNECTED set by the Noise task in between
 * (on_ws_control_status can fire before the connecting worker reaches its own LED update). */
void hl_led_status_set_unless_connected(led_state_t state) {
    taskENTER_CRITICAL();
    if (s_state != LED_STATE_WS_CONNECTED) set_state_locked(state);
    taskEXIT_CRITICAL();
}

led_state_t hl_led_status_get(void) { return s_state; }

/* For callbacks that block the hl_ui task (long-press reset): draw the current state's colour now. */
void hl_ui_render_now(void) {
    hl_rgb_t c = hl_led_color_at(s_state, now_ms() - s_state_since_ms);
    hl_led_pwm(c.r, c.g, c.b);
}

/* SW1 is also the BL616CL BOOT strap (GPIO36): a reset while it is held starts the ROM download mode instead of
 * the firmware (board 2026-11-04: long press -> reset 0.5 s later, button still held -> dark, silent board).
 * Call before any software reset that a button press can trigger. */
void hl_ui_wait_button_released(void) {
    if (!hl_key_pressed()) return;
    printf("[p6] waiting for the button to be released before restarting\r\n");
    while (hl_key_pressed()) vTaskDelay(pdMS_TO_TICKS(HL_UI_TICK_MS));
}

/* ---- upstream button.h ---- */
bool button_init(button_cb on_short_press, button_cb on_double_press, button_cb on_long_press) {
    s_short_cb = on_short_press;
    s_double_cb = on_double_press;
    s_long_cb = on_long_press;
    if (!ui_start()) return false;
    printf("[p6] button ready (GPIO%d: tap=confirm/open setup, 2x=ignored, hold %d..%ds then release=reset setup)\r\n",
           HL_KEY_PIN, HL_BTN_LONG_PRESS_MS / 1000, HL_BTN_LONG_ABANDON_MS / 1000);
    return true;
}

/* ---- test-only shell ---- */
static void manual_set(uint8_t r, uint8_t g, uint8_t b) {
    taskENTER_CRITICAL();
    s_manual_rgb = (hl_rgb_t){r, g, b};
    s_manual = true;
    taskEXIT_CRITICAL();
}

static int hl_led_cmd(int argc, char **argv) {
    if (argc < 2) {
        printf("[p6] ui: state=%d manual=%d short=%lu double=%lu long=%lu edges=%lu stack_free=%lu\r\n", (int)s_state,
               (int)s_manual, (unsigned long)s_n_short, (unsigned long)s_n_double, (unsigned long)s_n_long,
               (unsigned long)s_n_edges,
               s_task ? (unsigned long)(uxTaskGetStackHighWaterMark(s_task) * sizeof(StackType_t)) : 0UL);
        return 0;
    }
    const char *a = argv[1];
    bool on = argc < 3 || strcmp(argv[2], "off") != 0;
    uint8_t v = on ? 255 : 0;
    if (!strcmp(a, "auto")) {
        s_manual = false;
    } else if (!strcmp(a, "off")) {
        manual_set(0, 0, 0);
    } else if (!strcmp(a, "all")) {
        manual_set(v, v, v);
    } else if (!strcmp(a, "r")) {
        manual_set(v, 0, 0);
    } else if (!strcmp(a, "g")) {
        manual_set(0, v, 0);
    } else if (!strcmp(a, "b")) {
        manual_set(0, 0, v);
    } else if (!strcmp(a, "rgb") && argc >= 5) {
        manual_set((uint8_t)atoi(argv[2]), (uint8_t)atoi(argv[3]), (uint8_t)atoi(argv[4]));
    } else if (!strcmp(a, "state") && argc >= 3) {
        int n = atoi(argv[2]);
        if (n < LED_STATE_BOOT || n > LED_STATE_ERROR) {
            printf("state 0..%d\r\n", (int)LED_STATE_ERROR);
            return -1;
        }
        s_manual = false;
        led_status_set_state((led_state_t)n);
    } else {
        printf("usage: led | led auto | led r|g|b|all|off [on|off] | led rgb R G B | led state 0..%d\r\n",
               (int)LED_STATE_ERROR);
        return -1;
    }
    printf("ok\r\n");
    return 0;
}

static int hl_key_cmd(int argc, char **argv) {
    (void)argc;
    (void)argv;
    printf("key=%s (GPIO%d), edges=%lu short=%lu double=%lu long=%lu long_armed=%lu long_ignored=%lu\r\n",
           hl_key_pressed() ? "PRESSED" : "released", HL_KEY_PIN, (unsigned long)s_n_edges, (unsigned long)s_n_short,
           (unsigned long)s_n_double, (unsigned long)s_n_long, (unsigned long)s_n_long_armed,
           (unsigned long)s_n_long_ignored);
    return 0;
}

SHELL_CMD_EXPORT_ALIAS(hl_led_cmd, led, led status | auto | r/g/b/all/off | rgb R G B | state N);
SHELL_CMD_EXPORT_ALIAS(hl_key_cmd, key, show key state and button events);
