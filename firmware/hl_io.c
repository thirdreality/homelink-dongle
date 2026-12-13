/* HomeLink-616 board bring-up: board GPIO/PWM init + status LED start.
 * P6: the old hl_key task (power-on RGB self test + key edge printer) and the `led`/`key`/`blink` shell commands
 * are replaced by port/hl_ui.c (upstream led_status/button on one task; `led`, `key` test commands live there). */
#include <stdio.h>
#include "board_homelink.h"
#include "led_status.h"

void hl_io_start(void)
{
    hl_board_init();
    printf("[HL] board %s: LED R=GPIO%d G=GPIO%d B=GPIO%d (PWM0 CH1/CH0/CH2), key=GPIO%d\r\n", HL_BOARD_NAME,
           HL_LED_R_PIN, HL_LED_G_PIN, HL_LED_B_PIN, HL_KEY_PIN);
    /* upstream app_run: led_status_init() then LED_STATE_BOOT (orange) */
    if (!led_status_init()) {
        printf("[HL] LED init failed - continuing without status LED\r\n");
    }
    led_status_set_state(LED_STATE_BOOT);
}
