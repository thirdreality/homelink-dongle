/* HomeLink-616 P6 additions next to upstream led_status.h / button.h (implemented in port/hl_ui.c). */
#pragma once
#include "led_status.h"

/* Set `state` unless the LED already shows WS_CONNECTED (a connecting worker racing the Noise task). */
void hl_led_status_set_unless_connected(led_state_t state);
led_state_t hl_led_status_get(void);
/* Draw the current state's colour immediately (callers that block the hl_ui task). */
void hl_ui_render_now(void);
/* Block until SW1 (= BOOT strap) is released; call before a button-triggered software reset. */
void hl_ui_wait_button_released(void);
