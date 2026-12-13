/* HomeLink-616 rev A2 (v3_cw) board GPIO helpers. Pin map and its sources: board_homelink.h */
#include "board_homelink.h"
#include "bflb_gpio.h"
#include "bflb_pwm_v2.h"
#include "bflb_clock.h"

static struct bflb_device_s *s_gpio;
static struct bflb_device_s *s_pwm;
static const uint8_t s_led_pin[HL_LED_NUM] = { HL_LED_R_PIN, HL_LED_G_PIN, HL_LED_B_PIN };
/* P6: single-ended PWM0 mapping, BL616L datasheet 0.9.2 table 3.1 (reg_pwm1_io_sel=0):
 * GPIO9 -> PWM0_CH1P, GPIO8 -> PWM0_CH0P, GPIO6 -> PWM0_CH2P. bl616cldk board.c already enables the PWM0 clock
 * and selects GLB_PWM1_IO_SINGLE_END (in differential mode GPIO9/GPIO8 would share CH0 and could not mix). */
static const uint8_t s_led_ch[HL_LED_NUM] = { PWM_CH1, PWM_CH0, PWM_CH2 };
static uint8_t s_duty[HL_LED_NUM];
static bool s_ch_running[HL_LED_NUM];

void hl_board_init(void)
{
    s_gpio = bflb_device_get_by_name("gpio");
    s_pwm = bflb_device_get_by_name("pwm_v2_0");

    /* XCLK 40 MHz / 39 / 256 counts = ~4.0 kHz; threshold (0, v) = duty v/256, the scale of upstream's
     * 8-bit LEDC values. Channels start stopped (output = inactive = low = LED off). */
    struct bflb_pwm_v2_config_s cfg = {
        .clk_source = BFLB_SYSTEM_XCLK,
        .clk_div = HL_LED_PWM_CLK_DIV,
        .period = HL_LED_PWM_PERIOD,
    };
    bflb_pwm_v2_init(s_pwm, &cfg);
    struct bflb_pwm_v2_channel_config_s ch_cfg = {
        .positive_polarity = PWM_POLARITY_ACTIVE_HIGH, /* NPN low-side driver: high = LED on */
        .negative_polarity = PWM_POLARITY_ACTIVE_HIGH,
        .positive_stop_state = PWM_STATE_INACTIVE,
        .negative_stop_state = PWM_STATE_INACTIVE,
        .positive_brake_state = PWM_STATE_INACTIVE,
        .negative_brake_state = PWM_STATE_INACTIVE,
        .dead_time = 0,
    };
    for (int i = 0; i < HL_LED_NUM; i++) {
        bflb_pwm_v2_channel_init(s_pwm, s_led_ch[i], &ch_cfg);
        bflb_pwm_v2_channel_set_threshold(s_pwm, s_led_ch[i], 0, 0);
        bflb_pwm_v2_channel_positive_stop(s_pwm, s_led_ch[i]);
        s_duty[i] = 0;
        s_ch_running[i] = false;
    }
    bflb_pwm_v2_start(s_pwm);

    for (int i = 0; i < HL_LED_NUM; i++) {
        /* External 10k pull-downs already hold the NPN bases low; no internal pull needed. */
        bflb_gpio_init(s_gpio, s_led_pin[i], GPIO_FUNC_PWM0 | GPIO_ALTERNATE | GPIO_FLOAT | GPIO_SMT_EN | GPIO_DRV_1);
    }
    /* BOOT/GPIO36: external R5 20k pull-down; keep the internal pull off so the strap level is unchanged. */
    bflb_gpio_init(s_gpio, HL_KEY_PIN, GPIO_INPUT | GPIO_FLOAT | GPIO_SMT_EN | GPIO_DRV_0);
}

/* 0 = channel stopped (solid inactive level, no 1-count sliver), else threshold (0, v). */
static void led_duty(enum hl_led led, uint8_t v)
{
    if (!s_pwm || led >= HL_LED_NUM) {
        return;
    }
    if (v == 0) {
        if (s_ch_running[led]) {
            bflb_pwm_v2_channel_positive_stop(s_pwm, s_led_ch[led]);
            s_ch_running[led] = false;
        }
    } else {
        bflb_pwm_v2_channel_set_threshold(s_pwm, s_led_ch[led], 0, v);
        if (!s_ch_running[led]) {
            bflb_pwm_v2_channel_positive_start(s_pwm, s_led_ch[led]);
            s_ch_running[led] = true;
        }
    }
    s_duty[led] = v;
}

void hl_led_pwm(uint8_t r, uint8_t g, uint8_t b)
{
    led_duty(HL_LED_R, r);
    led_duty(HL_LED_G, g);
    led_duty(HL_LED_B, b);
}

void hl_led_set(enum hl_led led, bool on)
{
    led_duty(led, on ? 255 : 0);
}

void hl_led_rgb(bool r, bool g, bool b)
{
    hl_led_pwm(r ? 255 : 0, g ? 255 : 0, b ? 255 : 0);
}

uint8_t hl_led_duty(enum hl_led led)
{
    return led < HL_LED_NUM ? s_duty[led] : 0;
}

bool hl_key_pressed(void)
{
    if (!s_gpio) {
        return false;
    }
    return bflb_gpio_read(s_gpio, HL_KEY_PIN) == (bool)HL_KEY_ACTIVE_HIGH;
}
