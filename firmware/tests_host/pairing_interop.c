/* HomeLink-616 P5.1 host interop: the vendored upstream link_pairing.c as a line-oriented "device" on stdin/stdout,
 * driven by tests_host/pairing_interop.py with an INDEPENDENT phone implementation (Python cryptography). The
 * upstream harness only checks link_pairing.c against itself; this catches self-consistent wire bugs (nonce/AAD/
 * key-direction) that the harness cannot.
 *   in:  HELLO <json> | ENC <json> | FINISHED | ARM | PRESS | STATUS <s> | JSONOUT <json>
 *   out: one line per command: OK <json> | ERR <code> | GEN <n>
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "psa/crypto.h"
#define CONFIG_HOMEHUB_PAIRING_AUTH_EPOCH 1   /* same as port/include/sdkconfig.h (community: epoch unused) */
int64_t test_now = 1;
int test_fuse_state, test_efuse_reads;
#include "link_pairing.c"

/* SYNC 14aa2e13: link_pairing.c draws through upstream's secure_random.c (compiled in), which asks whether a radio
 * is on. The interop "device" always has its BT controller enabled. */
#include "esp_bt.h"
esp_bt_controller_status_t esp_bt_controller_get_status(void) { return ESP_BT_CONTROLLER_STATUS_ENABLED; }

static char line[1 << 16];

int main(void) {
    link_pairing_init("homelink-3025d9", "hatch-link:4c:a0:3d:30:25:d9", "4c:a0:3d:30:25:d9", "homelink616-p5",
                      "mgst_TEST_ONLY_NOT_A_REAL_TOKEN_0123456789");
    uint32_t gen = 0;
    while (fgets(line, sizeof line, stdin)) {
        line[strcspn(line, "\n")] = 0;
        if (!strncmp(line, "HELLO ", 6)) {
            cJSON *j = cJSON_Parse(line + 6);
            char *reply = NULL;
            const char *err = link_pairing_handle_client_hello(j, &reply);
            if (err) printf("ERR %s\n", err); else printf("OK %s\n", reply);
            free(reply);
            cJSON_Delete(j);
        } else if (!strncmp(line, "ENC ", 4)) {
            cJSON *j = cJSON_Parse(line + 4);
            char *plain = NULL;
            const char *err = link_pairing_decrypt_command(j, &plain);
            if (err) printf("ERR %s\n", err); else printf("OK %s\n", plain);
            free(plain);
            cJSON_Delete(j);
        } else if (!strcmp(line, "FINISHED")) {
            gen = link_pairing_handle_client_finished();
            printf("GEN %lu\n", (unsigned long)gen);
        } else if (!strcmp(line, "ARM")) {
            printf("GEN %d\n", link_pairing_arm_confirmation(gen) ? 1 : 0);
        } else if (!strcmp(line, "PRESS")) {
            /* SYNC 14aa2e13 (#453): a press only confirms when it BEGAN at or after the prompt (ARM). test_now is the
             * fake clock, so this is "a press that started now". */
            uint32_t g = link_pairing_confirm_active_session(test_now);
            if (g) gen = g; /* a refused press must not clobber the session generation */
            printf("GEN %lu\n", (unsigned long)g);
        } else if (!strncmp(line, "STATUS ", 7)) {
            /* SYNC 093f5309 (#601): "STATUS <status>" or "STATUS <status> <reason>" */
            char *reason = strchr(line + 7, ' ');
            if (reason) *reason++ = '\0';
            char *env = link_pairing_encrypt_status(line + 7, reason, gen, NULL);
            if (env) printf("OK %s\n", env); else printf("ERR none\n");
            free(env);
        } else if (!strncmp(line, "JSONOUT ", 8)) {
            char *env = link_pairing_encrypt_json(line + 8, gen, NULL);
            if (env) printf("OK %s\n", env); else printf("ERR none\n");
            free(env);
        } else {
            printf("ERR badcmd\n");
        }
        fflush(stdout);
    }
    return 0;
}
