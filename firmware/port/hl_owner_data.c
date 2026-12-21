/* HomeLink-616 upstream sync 3 (093f5309): stand-in for upstream esp32/main/owner_data.c (kept verbatim, NOT compiled,
 * as muse/owner_data.c). Header: muse/owner_data.h (verbatim).
 *
 * Upstream's owner-data wipe removes what an owner leaves on a gadget BESIDE the pairing when it changes hands: every
 * entry of the Muse NVS partition outside a keep list, the data partitions ("apps", "files", "mg_queue", crash dump),
 * the passcode lock, the avatar face, the BLE bond store, the Wi-Fi driver's own copy of the network, and whatever a
 * component wrote back from RAM before the restart. It depends on esp_partition, NVS iteration, muse_restart and half a
 * dozen components this product does not have.
 *
 * On Home Link 616 the only owner state is the pairing itself, which muse/config_store.c (verbatim) erases in its
 * own order: there are no apps, files, clips, avatar, passcode or settings, hl_ble_bl.c keeps no bonds
 * (CONFIG_BT_SETTINGS=n), and the connectivity history is RAM-only on this port (nvs_get_stats stub). So every
 * function here reports "nothing owed / done". What that does NOT cover is listed per function and in SYNC_NOTES3.md.
 * Nothing here has run on a board. */
#include <stdatomic.h>
#include <stdbool.h>

#include "owner_data.h"

/* An owner's forget ran this boot: upstream restarts before a new owner uses the gadget, and the port's callers do
 * (every unpair / reset ends in a restart). Real state, not a stub. */
static atomic_bool s_forgot = ATOMIC_VAR_INIT(false);

/* SYNC-STUB: records nothing and erases nothing; only notes that an owner's forget ran (restart owed). Real: wipes
 * the owner's NVS entries outside the keep list and marks the data partitions for erase. Not covered here: keys in
 * the "homehub" namespace that config_store.c does not own (none are written by this port today), and - with
 * forget_wifi - the Wi-Fi driver's own stored copy of the network, if the BL wifi_mgmr keeps one (not verified). */
bool owner_data_forget(const char *why, bool forget_wifi) {
    (void)why;
    (void)forget_wifi;
    atomic_store(&s_forgot, true);
    return true;
}

/* SYNC-STUB: nothing set by hand before a first setup exists on this product; returns true, no restart owed. */
bool owner_data_forget_unowned(const char *why) {
    (void)why;
    return true;
}

/* SYNC-STUB: returns true. Real: erases the passcode lock, the avatar face, every key of Link's store that
 * config_store.c does not own, and (bonds) the BLE stack's bond store. None of those exist on this port. */
bool owner_data_forget_late(bool bonds) {
    (void)bonds;
    return true;
}

/* SYNC-STUB: never owed (no mark is ever written by owner_data_forget above). */
bool owner_data_late_owed(void) { return false; }

/* SYNC-STUB: no partition wipe to resume at boot. */
void owner_data_resume(void) {}

/* SYNC-STUB: owner_data_forget never fails for lack of room. */
bool owner_data_short_of_room(void) { return false; }

bool owner_data_restart_owed(void) { return atomic_load(&s_forgot); }

/* SYNC-STUB: nothing is written back from RAM by any component here, so there is nothing to sweep at the restart. */
void owner_data_sweep_at_restart(void) {}

/* SYNC-STUB: see owner_data_sweep_at_restart; returns true (all erased). */
bool owner_data_sweep_before_answer(void) { return true; }

/* SYNC-STUB: see owner_data_sweep_at_restart; returns true. */
bool owner_data_sweep_early(void) { return true; }

/* SYNC-STUB: returns true without erasing anything. Real: erases the Wi-Fi driver's and Muse's own copies of the
 * saved networks (outside config_store). This port never asks the BL Wi-Fi manager to store a network (connects are
 * issued with explicit ssid/password from wifi_known); whether the SDK keeps a copy on its own is NOT verified. */
bool owner_data_forget_wifi_copies(void) { return true; }
