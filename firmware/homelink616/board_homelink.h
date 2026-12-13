/*
 * HomeLink-616 rev A2 (v3_cw) board pin map.
 *
 * Source of truth: v3_cw netlist (homelink616/layout/v3_cw/out/revised.net), cross-checked with
 * the schematic generator and the TRWB20 module pin table:
 *   U1.7  -> LED_R -> R9 1k -> Q1 (BC846 NPN) -> R6 220R -> D4 red cathode     (R12 10k pull-down)
 *   U1.9  -> LED_G -> R10 1k -> Q1           -> R7 220R -> D4 green cathode   (R13 10k pull-down)
 *   U1.11 -> LED_B -> R11 1k -> Q2           -> R8 220R -> D4 blue cathode    (R14 10k pull-down)
 *   D4 common anode = VBUS (5 V).  => GPIO high = LED on.
 *   U1.BT -> BOOT (GPIO36): SW1 to +3V3 via R4 1k, R5 20k pull-down.  => pressed reads 1.
 *   U1.TX/RX -> GPIO34/35 -> CH340E (console, set up by bl616cldk/board.c).
 *   U1.5  -> GPIO10 -> TP8 (spare).
 * TRWB20 pad -> BL616CL GPIO: 5=GPIO10, 7=GPIO9, 9=GPIO8, 11=GPIO6 (V0.5 production schematic).
 */
#ifndef _BOARD_HOMELINK_H_
#define _BOARD_HOMELINK_H_

#include <stdbool.h>
#include <stdint.h>
#include "bflb_gpio.h"

#ifdef CONFIG_PSRAM
#define HL_BOARD_NAME   "HomeLink616_B1_v13"      /* PSRAM build = B1 board; same LED/key pins as A2 */
#else
#define HL_BOARD_NAME   "HomeLink616_A2_v3_cw"
#endif

#define HL_LED_R_PIN    GPIO_PIN_9
#define HL_LED_G_PIN    GPIO_PIN_8
#define HL_LED_B_PIN    GPIO_PIN_6
#define HL_KEY_PIN      GPIO_PIN_36   /* also the ROM BOOT strap: held at power-on => UART download mode */
#define HL_SPARE_PIN    GPIO_PIN_10   /* TP8 */

#define HL_LED_ACTIVE_HIGH  1         /* NPN low-side drivers */
#define HL_LED_PWM_CLK_DIV  39        /* P6: XCLK 40 MHz / 39 / 256 = ~4.0 kHz (upstream LEDC: 5 kHz, 8 bit) */
#define HL_LED_PWM_PERIOD   256
#define HL_KEY_ACTIVE_HIGH  1         /* pressed = 1 (R4 to 3V3, R5 20k to GND) */

enum hl_led { HL_LED_R = 0, HL_LED_G = 1, HL_LED_B = 2, HL_LED_NUM };

void hl_board_init(void);               /* LEDs off (PWM0, single-ended), key as input; call after board_init() */
void hl_led_pwm(uint8_t r, uint8_t g, uint8_t b); /* duty 0..255 of 256 (upstream LEDC 8-bit scale) */
void hl_led_set(enum hl_led led, bool on);        /* full on (255) / off */
void hl_led_rgb(bool r, bool g, bool b);
uint8_t hl_led_duty(enum hl_led led);
bool hl_key_pressed(void);

#endif
