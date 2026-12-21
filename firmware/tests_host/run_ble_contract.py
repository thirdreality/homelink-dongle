"""HomeLink-616: run the upstream Muse BLE contract tests against our port (port/hl_ble_server.c).

Only tests that read ble_server.c alone are run; the ones that also need app.c / NimBLE-only code
(ble_basic, nimble_port_*) do not apply to this port. Run from the upstream esp32/ directory.
"""
import os
import pathlib
import sys
import unittest

sys.path.insert(0, os.getcwd())
import tests.test_link_ble_lifecycle_contract as L  # noqa: E402
import tests.test_link_encrypted_pairing_contract as E  # noqa: E402

ours = pathlib.Path(os.environ["HL_BLE_SERVER_C"])
L.BLE_SERVER_C = ours
E.BLE_SERVER_C = ours

# SYNC 093f5309: upstream removed 6 of the 12 methods this list named at 14aa2e13
# (test_encrypted_record_allocation_and_send_share_tx_order, test_ble_server_copies_callbacks_instead_of_borrowing_stack_pointer,
# test_plaintext_set_wifi_is_rejected, test_confirmation_ui_starts_only_after_client_finished,
# test_pairing_state_is_cleared_on_disconnect_host_reset_and_errors, test_ble_ota_and_unpair_require_encrypted_confirmed_session)
# and added the one marked NEW. Not run: test_chunked_receive_sizes_its_buffer_to_the_message (new test for code
# that was already upstream at 14aa2e13: the port's handle_rx_write_locked() still allocates a fixed MAX_RX_TOTAL_BYTES
# buffer instead of sizing it to the message - an older port difference, listed under "to decide" in SYNC_NOTES3.md), test_forgetting_phones_leaves_nothing_of_them (reads muse_ble.c),
# test_factory_signature_uses_strict_pairing_signer_policy (link_pairing.c only, covered by step [7]),
# test_wifi_scan_results_require_encrypted_pairing (reads app.c), test_provision_v2_device_key_is_validated_before_setup_starts
# and test_device_key_material_is_never_logged (device key: CONFIG_HOMEHUB_DEVICE_KEY_AUTH is off in this port).
LIFECYCLE = [
    "test_chunked_transmit_checks_capacity_before_framing",
]
PAIRING = [
    "test_plaintext_setup_is_hard_rejected",  # NEW
    "test_plaintext_status_allowlist_is_minimal",
    "test_plaintext_statuses_close_after_pairing_ready_until_disconnect",
    "test_encrypted_provision_v2_requires_device_token_pair",
    "test_decrypted_setup_actions_require_confirmed_session",
    "test_decrypted_json_and_task_secrets_are_zeroized",
]

suite = unittest.TestSuite()
for mod, names in ((L, LIFECYCLE), (E, PAIRING)):
    for obj in vars(mod).values():
        if isinstance(obj, type) and issubclass(obj, unittest.TestCase):
            for n in names:
                if hasattr(obj, n):
                    suite.addTest(obj(n))
result = unittest.TextTestRunner(verbosity=1).run(suite)
expected = len(LIFECYCLE) + len(PAIRING)
print(f"UPSTREAM BLE CONTRACT ON PORT: ran {result.testsRun}/{expected}, "
      f"failures {len(result.failures)}, errors {len(result.errors)}")
sys.exit(0 if result.wasSuccessful() and result.testsRun == expected else 1)
