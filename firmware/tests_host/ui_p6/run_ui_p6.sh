#!/bin/bash
# P6 host test: port/hl_ui_logic.c vs the upstream led_status.c / button.c (compiled unmodified from the Muse SDK).
# Usage: run_ui_p6.sh <out_dir>
set -u
A=$(cd "$(dirname "$0")/../.." && pwd)
UP=${HL_MUSE_UP:-${MUSE_UPSTREAM:-$(cd "$A/../_deps/muse-gadget-sdk/esp32" && pwd)}}
OUT=${1:?out dir}
gcc -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function -Wno-unused-parameter -fsanitize=address,undefined \
  -DCONFIG_HOMEHUB_LED_BACKEND_PWM_RGB=1 -DCONFIG_HOMEHUB_BUTTON_GPIO=36 -DESP_PLATFORM \
  -I$A/tests_host/ui_p6/fake -I$A/muse -I$A/port/include -I$UP/components/muse_restart/include \
  $A/tests_host/ui_p6/test_ui_p6.c $UP/main/led_status.c $UP/main/button.c ${HL_UI_LOGIC_C:-$A/port/hl_ui_logic.c} \
  -lm -o $OUT/ui_p6 && $OUT/ui_p6
