/*
 * HomeLink-616 P4 placeholder for Muse link_pairing.h (upstream header, unchanged).
 *
 * Encrypted setup (ECDH P-256 + AES-GCM session, physical confirmation, provisioning gate) is P5. Until then
 * this stub keeps ble_server's security posture: plaintext setup is always blocked, no session can ever
 * become ready/confirmed, nothing can be encrypted (so only allowlisted plaintext statuses go out), and
 * every pairing entry point answers with an allowlisted error so a phone sees a definite refusal.
 */
#include "link_pairing.h"

#include <stddef.h>

void link_pairing_init(const char *node_id, const char *device_id, const char *mac,
                       const char *firmware_version, const char *sdk_token) {
    (void)node_id; (void)device_id; (void)mac; (void)firmware_version; (void)sdk_token;
}

void link_pairing_reset(void) {}

void link_pairing_add_device_info(cJSON *root) { (void)root; }

bool link_pairing_plaintext_setup_blocked(void) { return true; }

const char *link_pairing_handle_client_hello(cJSON *root, char **response_json) {
    (void)root;
    if (response_json) *response_json = NULL;
    return "error_pairing_unavailable";  /* P5: encrypted pairing not implemented yet */
}

const char *link_pairing_decrypt_command(cJSON *root, char **plaintext_json) {
    (void)root;
    if (plaintext_json) *plaintext_json = NULL;
    return "error_pairing_decrypt";
}

uint32_t link_pairing_handle_client_finished(void) { return 0; }
bool link_pairing_confirmation_required(void) { return false; }
bool link_pairing_arm_confirmation(uint32_t generation) { (void)generation; return false; }
uint32_t link_pairing_confirm_active_session(void) { return 0; }
bool link_pairing_session_confirmed(void) { return false; }
uint32_t link_pairing_mark_provisioning_active(void) { return 0; }
bool link_pairing_provisioning_session_valid(uint32_t generation) { (void)generation; return false; }
bool link_pairing_extend_provisioning_deadline(uint32_t generation) { (void)generation; return false; }

bool link_pairing_commit_provisioning(uint32_t generation, bool (*commit)(void)) {
    (void)generation; (void)commit;
    return false;
}

uint32_t link_pairing_session_generation(void) { return 0; }
bool link_pairing_session_is_current(uint32_t generation) { (void)generation; return false; }
bool link_pairing_record_session_is_current(uint32_t generation) { (void)generation; return false; }
bool link_pairing_reset_session(uint32_t generation) { (void)generation; return false; }
const char *link_pairing_sign_factory_test(void) { return NULL; }

char *link_pairing_encrypt_status(const char *status, uint32_t generation, uint32_t *record_generation) {
    (void)status; (void)generation;
    if (record_generation) *record_generation = 0;
    return NULL;
}

char *link_pairing_encrypt_json(const char *plain_json, uint32_t generation, uint32_t *record_generation) {
    (void)plain_json; (void)generation;
    if (record_generation) *record_generation = 0;
    return NULL;
}
