/* P6 host test: port/hl_ui_logic.c against the UPSTREAM sources compiled unmodified from the Muse SDK tree
 * (esp32/main/led_status.c PWM-RGB backend + esp32/main/button.c) on fake FreeRTOS/LEDC/GPIO with a simulated
 * clock. Upstream tasks are infinite loops: vTaskDelay advances the clock and longjmps out at the end time.
 *   [A] every LED state: upstream led_task colour timeline == hl_led_color_at(state, t) for every ms in 0..6 s
 *   [B] button: scripted + 3000 random press traces, upstream button_task (50 ms poll) events == hl_button_step
 *       events at the same poll instants (type and time)
 *   [C] button at HomeLink's 20 ms poll: scripted cases give the expected event types
 * Prints one "UI P6 HOST TEST: N passed, M failed" line. */
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "driver/ledc.h"
#include "driver/gpio.h"
#include "led_status.h"
#include "button.h"
#include "stack_monitor.h"
#include "hl_ui_logic.h"

static int g_pass, g_fail;
#define CHECK(c, ...) do { if (c) g_pass++; else { g_fail++; printf("FAIL: " __VA_ARGS__); printf("\n"); } } while (0)

/* ---- fake clock / FreeRTOS ---- */
static int64_t g_now_us, g_end_us;
static jmp_buf g_jmp;
static TaskFunction_t g_last_task;
BaseType_t xTaskCreate(TaskFunction_t fn, const char *n, uint32_t s, void *a, UBaseType_t p, TaskHandle_t *h) {
    (void)n; (void)s; (void)a; (void)p; if (h) *h = (TaskHandle_t)1; g_last_task = fn; return pdPASS;
}
void vTaskDelay(TickType_t t) { g_now_us += (int64_t)t * 1000; if (g_now_us >= g_end_us) longjmp(g_jmp, 1); }
uint32_t ulTaskNotifyTake(BaseType_t c, TickType_t t) { (void)c; vTaskDelay(t); return 0; }
SemaphoreHandle_t xSemaphoreCreateMutex(void) { return (SemaphoreHandle_t)1; }
BaseType_t xSemaphoreTake(SemaphoreHandle_t s, TickType_t t) { (void)s; (void)t; return pdTRUE; }
BaseType_t xSemaphoreGive(SemaphoreHandle_t s) { (void)s; return pdTRUE; }
int64_t esp_timer_get_time(void) { return g_now_us; }
void stack_monitor_poll(stack_monitor_t *s) { (void)s; }
void stack_monitor_record(stack_monitor_t *s) { (void)s; }

/* ---- fake LEDC: record the colour each time the blue channel is updated (led_hw_set_color order R,G,B) ---- */
#define MAXREC 20000
static uint32_t g_duty[3];
static struct { int64_t t_ms; hl_rgb_t c; } g_rec[MAXREC];
static int g_nrec;
esp_err_t ledc_timer_config(const ledc_timer_config_t *c) { (void)c; return ESP_OK; }
esp_err_t ledc_channel_config(const ledc_channel_config_t *c) { (void)c; return ESP_OK; }
esp_err_t ledc_set_duty(ledc_mode_t m, ledc_channel_t ch, uint32_t d) { (void)m; g_duty[ch] = d; return ESP_OK; }
esp_err_t ledc_update_duty(ledc_mode_t m, ledc_channel_t ch) {
    (void)m;
    if (ch == LEDC_CHANNEL_2 && g_nrec < MAXREC) {
        g_rec[g_nrec].t_ms = g_now_us / 1000;
        g_rec[g_nrec].c = (hl_rgb_t){(uint8_t)g_duty[0], (uint8_t)g_duty[1], (uint8_t)g_duty[2]};
        g_nrec++;
    }
    return ESP_OK;
}

/* ---- fake GPIO: press trace (upstream button is active-low) ---- */
typedef struct { int down_ms, up_ms; } press_t;
static const press_t *g_trace;
static int g_ntrace;
static bool trace_pressed(int64_t t_ms) {
    for (int i = 0; i < g_ntrace; i++) if (t_ms >= g_trace[i].down_ms && t_ms < g_trace[i].up_ms) return true;
    return false;
}
esp_err_t gpio_config(const gpio_config_t *c) { (void)c; return ESP_OK; }
int gpio_get_level(int gpio) { (void)gpio; return trace_pressed(g_now_us / 1000) ? 0 : 1; }

typedef struct { int ev; int64_t t_ms; } evrec_t;
static evrec_t g_up_ev[64]; static int g_nup;
static void up_rec(int ev) { if (g_nup < 64) { g_up_ev[g_nup].ev = ev; g_up_ev[g_nup].t_ms = g_now_us / 1000; g_nup++; } }
static void cb_short(void) { up_rec(HL_BTN_SHORT); }
static void cb_double(void) { up_rec(HL_BTN_DOUBLE); }
static void cb_long(void) { up_rec(HL_BTN_LONG); }

static void run_task_until(TaskFunction_t fn, int64_t end_ms) {
    g_now_us = 0; g_end_us = end_ms * 1000;
    if (setjmp(g_jmp) == 0) fn(NULL);
}

static TaskFunction_t g_btn_task;
static int run_upstream_buttons(const press_t *tr, int n, int64_t end_ms) {
    g_trace = tr; g_ntrace = n; g_nup = 0;
    run_task_until(g_btn_task, end_ms);
    return g_nup;
}
static int run_port_buttons(const press_t *tr, int n, int64_t end_ms, int poll_ms, evrec_t *out) {
    g_trace = tr; g_ntrace = n;
    hl_button_t b; memset(&b, 0, sizeof(b));
    int k = 0;
    for (int64_t t = 0; t < end_ms; t += poll_ms) {
        hl_btn_event_t e = hl_button_step(&b, trace_pressed(t), t * 1000);
        if (e != HL_BTN_NONE && k < 64) { out[k].ev = e; out[k].t_ms = t; k++; }
    }
    return k;
}

static const char *state_name(int s) {
    static const char *n[] = {"BOOT", "SETUP_IDLE", "BLE_ADVERTISING", "BLE_CONNECTED", "PAIRING_CONFIRM_REQUIRED",
                              "WIFI_CONNECTING", "WIFI_CONNECTED", "AUTH_OK", "VM_SWITCHING", "VM_OK",
                              "WS_CONNECTED", "WS_DISCONNECTED", "UNPAIRED", "ERROR"};
    return (s >= 0 && s <= LED_STATE_ERROR) ? n[s] : "?";
}

int main(void) {
    /* [A] LED */
    CHECK(led_status_init(), "upstream led_status_init");
    TaskFunction_t led_task = g_last_task;
    for (int s = LED_STATE_BOOT; s <= LED_STATE_ERROR; s++) {
        led_status_set_state((led_state_t)s);
        g_nrec = 0;
        run_task_until(led_task, 6000);
        int mism = 0, first = -1, distinct = 0;
        hl_rgb_t prev = {255, 255, 255};
        for (int t = 0, r = -1; t < 6000; t++) {
            while (r + 1 < g_nrec && g_rec[r + 1].t_ms <= t) r++;
            hl_rgb_t up = r >= 0 ? g_rec[r].c : (hl_rgb_t){0, 0, 0};
            hl_rgb_t me = hl_led_color_at((led_state_t)s, (uint32_t)t);
            if (memcmp(&up, &me, sizeof(up)) != 0) { mism++; if (first < 0) first = t; }
            if (memcmp(&up, &prev, sizeof(up)) != 0) { distinct++; prev = up; }
        }
        CHECK(g_nrec > 0 && mism == 0, "LED %s: %d ms differ (first at %d ms), %d upstream writes", state_name(s), mism,
              first, g_nrec);
        if (s == LED_STATE_BLE_ADVERTISING || s == LED_STATE_PAIRING_CONFIRM_REQUIRED)
            CHECK(distinct > 100, "LED %s breathes (%d colour changes in 6 s)", state_name(s), distinct);
    }

    /* [B] buttons vs upstream at the upstream 50 ms poll */
    CHECK(button_init(cb_short, cb_double, cb_long), "upstream button_init");
    g_btn_task = g_last_task;
    static const press_t sc_short[] = {{1000, 1200}};
    static const press_t sc_double[] = {{1000, 1150}, {1400, 1550}};
    static const press_t sc_triple[] = {{1000, 1100}, {1300, 1400}, {1600, 1700}};
    static const press_t sc_glitch[] = {{1000, 1030}};
    static const press_t sc_hold1200[] = {{1000, 2200}};
    static const press_t sc_long[] = {{1000, 7000}};
    static const press_t sc_tap_long[] = {{1000, 1200}, {1300, 7500}};
    static const press_t sc_two_shorts[] = {{1000, 1200}, {1700, 1900}};
    /* exp_ev = 50 ms poll (upstream); exp20 = 20 ms poll. A 30 ms press seen by two 50 ms samples counts as 50 ms
     * held (upstream quirk); at 20 ms it is 40 ms and ignored. */
    struct { const char *name; const press_t *tr; int n; int exp_ev; int exp20; } sc[] = {
        {"short", sc_short, 1, HL_BTN_SHORT, HL_BTN_SHORT},
        {"double", sc_double, 2, HL_BTN_DOUBLE, HL_BTN_DOUBLE},
        {"triple", sc_triple, 3, HL_BTN_DOUBLE, HL_BTN_DOUBLE},
        {"30ms glitch", sc_glitch, 1, HL_BTN_SHORT, HL_BTN_NONE},
        {"1.2 s hold", sc_hold1200, 1, HL_BTN_NONE, HL_BTN_NONE},
        {"6 s hold", sc_long, 1, HL_BTN_LONG, HL_BTN_LONG},
        {"tap then hold", sc_tap_long, 2, HL_BTN_LONG, HL_BTN_LONG},
        {"two shorts 500ms apart", sc_two_shorts, 2, HL_BTN_SHORT, HL_BTN_SHORT},
    };
    for (size_t i = 0; i < sizeof(sc) / sizeof(sc[0]); i++) {
        evrec_t me[64];
        int nu = run_upstream_buttons(sc[i].tr, sc[i].n, 10000);
        int nm = run_port_buttons(sc[i].tr, sc[i].n, 10000, 50, me);
        int same = nu == nm;
        for (int k = 0; same && k < nu; k++) same = me[k].ev == g_up_ev[k].ev && me[k].t_ms == g_up_ev[k].t_ms;
        CHECK(same, "button %s: upstream %d events, port %d", sc[i].name, nu, nm);
        CHECK(sc[i].exp_ev == HL_BTN_NONE ? nu == 0 : (nu >= 1 && g_up_ev[nu - 1].ev == sc[i].exp_ev),
              "button %s: expected event %d, upstream last %d (n=%d)", sc[i].name, sc[i].exp_ev,
              nu ? g_up_ev[nu - 1].ev : 0, nu);
    }
    srand(6);
    int rnd_bad = 0, rnd_events = 0;
    for (int it = 0; it < 3000; it++) {
        press_t tr[8]; int n = 1 + rand() % 6; int t = 200 + (rand() % 20) * 10;
        for (int k = 0; k < n; k++) {
            int len = (rand() % 4 == 0) ? (rand() % 700) * 10 : (rand() % 130) * 10 + 10;
            tr[k].down_ms = t; tr[k].up_ms = t + len; t += len + 10 + (rand() % 90) * 10;
        }
        evrec_t me[64];
        int nu = run_upstream_buttons(tr, n, t + 8000);
        int nm = run_port_buttons(tr, n, t + 8000, 50, me);
        int same = nu == nm;
        for (int k = 0; same && k < nu; k++) same = me[k].ev == g_up_ev[k].ev && me[k].t_ms == g_up_ev[k].t_ms;
        if (!same) rnd_bad++;
        rnd_events += nu;
    }
    CHECK(rnd_bad == 0 && rnd_events > 1000, "button random traces: %d of 3000 differ (%d upstream events)", rnd_bad,
          rnd_events);

    /* [C] HomeLink 20 ms poll: same classification on the scripted cases */
    for (size_t i = 0; i < sizeof(sc) / sizeof(sc[0]); i++) {
        evrec_t me[64];
        int nm = run_port_buttons(sc[i].tr, sc[i].n, 10000, 20, me);
        CHECK(sc[i].exp20 == HL_BTN_NONE ? nm == 0 : (nm >= 1 && me[nm - 1].ev == sc[i].exp20),
              "20ms poll %s: expected %d, got last %d (n=%d)", sc[i].name, sc[i].exp20, nm ? me[nm - 1].ev : 0, nm);
    }
    /* long press fires while still held, at >= 5000 ms */
    {
        evrec_t me[64];
        int nm = run_port_buttons(sc_long, 1, 10000, 20, me);
        CHECK(nm == 1 && me[0].t_ms >= 6000 && me[0].t_ms < 6020 && me[0].t_ms < sc_long[0].up_ms,
              "20ms poll long press time %lld", nm ? (long long)me[0].t_ms : -1LL);
    }

    /* [D] HomeLink long-press gate (0.9.0-rc2): armed at 5 s, committed on release, dropped at 30 s */
    {
        struct { const char *name; press_t tr[2]; int n; int64_t end_ms; int exp[3]; int64_t at_ms[3]; int nexp; } g[] = {
            {"hold 6 s", {{1000, 7000}}, 1, 12000, {HL_LONG_ARMED, HL_LONG_COMMIT}, {6000, 7000}, 2},
            {"hold 29 s", {{1000, 30000}}, 1, 40000, {HL_LONG_ARMED, HL_LONG_COMMIT}, {6000, 30000}, 2},
            {"hold 40 s (stuck line, then freed)", {{1000, 41000}}, 1, 50000, {HL_LONG_ARMED, HL_LONG_CANCEL}, {6000, 31000}, 2},
            {"held for ever", {{1000, 600000}}, 1, 300000, {HL_LONG_ARMED, HL_LONG_CANCEL}, {6000, 31000}, 2},
            {"hold 4.9 s", {{1000, 5900}}, 1, 12000, {0}, {0}, 0},
            {"stuck 40 s, later a real 6 s hold", {{1000, 41000}, {50000, 56000}}, 2, 70000,
             {HL_LONG_ARMED, HL_LONG_CANCEL, HL_LONG_ARMED}, {6000, 31000, 55000}, 3},
        };
        for (size_t i = 0; i < sizeof(g) / sizeof(g[0]); i++) {
            g_trace = g[i].tr; g_ntrace = g[i].n;
            hl_button_t b; memset(&b, 0, sizeof(b));
            hl_long_gate_t lg; memset(&lg, 0, sizeof(lg));
            int k = 0, ok = 1, armed_ms = 0, shorts = 0;
            int got[8]; int64_t got_ms[8];
            for (int64_t t = 0; t < g[i].end_ms; t += 20) {
                bool pr = trace_pressed(t);
                hl_btn_event_t e = hl_button_step(&b, pr, t * 1000);
                if (e == HL_BTN_SHORT || e == HL_BTN_DOUBLE) shorts++;
                hl_long_ev_t le = hl_long_gate_step(&lg, &b, e, pr, t * 1000);
                if (le != HL_LONG_NONE && k < 8) { got[k] = le; got_ms[k] = t; k++; }
                if (lg.armed) armed_ms += 20;
            }
            int want = g[i].nexp;
            if (i == 5) want = 4; /* the second hold also commits at its release (56000) */
            ok = k == want;
            for (int j = 0; ok && j < g[i].nexp; j++) ok = got[j] == g[i].exp[j] && got_ms[j] >= g[i].at_ms[j] && got_ms[j] < g[i].at_ms[j] + 20;
            if (ok && i == 5) ok = got[3] == HL_LONG_COMMIT && got_ms[3] >= 56000 && got_ms[3] < 56020;
            CHECK(ok && shorts == 0, "long gate %s: %d events (want %d), first %d at %lld, shorts %d", g[i].name, k, want,
                  k ? got[0] : 0, k ? (long long)got_ms[0] : -1LL, shorts);
            if (i == 3) CHECK(armed_ms >= 24980 && armed_ms <= 25020, "long gate held for ever: armed %d ms (want 25000)", armed_ms);
        }
        hl_rgb_t pc = hl_long_armed_color(), un = hl_led_color_at(LED_STATE_UNPAIRED, 0);
        CHECK(memcmp(&pc, &un, sizeof(pc)) == 0, "armed colour = unpaired purple");
    }

    printf("UI P6 HOST TEST: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
