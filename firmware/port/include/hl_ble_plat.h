/*
 * HomeLink-616 P4: the BLE stack seam under port/hl_ble_server.c (Muse ble_server.h, upstream header unchanged).
 *
 * Contract (matches how upstream ble_server.c relies on NimBLE):
 *  - Every event (sync, connect, disconnect, subscribe, MTU, RX write, posted call) is delivered to the
 *    registered handler on ONE task, in order — the role NimBLE's host task plays upstream. The server's
 *    state (s_conn_handle, s_subscribed, s_mtu, RX reassembly) is therefore only touched from that task
 *    plus the documented cross-task calls (notify / adv / terminate), exactly like upstream.
 *  - RX data in an event is owned by the platform and valid only during the handler call.
 *  - hl_ble_plat_read_tx is called on the stack's own thread for GATT reads of the TX characteristic.
 *
 * Implementations: port/hl_ble_bl.c (Bouffalo blestack) on target; tests_host/test_ble_p4.c (scripted fake).
 */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define HL_BLE_CONN_NONE 0xFFFFu

typedef enum {
    HL_BLE_EV_SYNC = 1,    /* stack ready (first start or restart after power_off) */
    HL_BLE_EV_RESET,       /* stack reset underneath us (NimBLE on_reset equivalent) */
    HL_BLE_EV_CONNECT,     /* status: 0 ok, else HCI error; conn: handle */
    HL_BLE_EV_DISCONNECT,  /* status: HCI reason */
    HL_BLE_EV_SUBSCRIBE,   /* value: 1 notify enabled on TX, 0 disabled */
    HL_BLE_EV_MTU,         /* value: ATT MTU */
    HL_BLE_EV_RX,          /* data/len: one write to the RX characteristic */
    HL_BLE_EV_CALL,        /* fn(arg) posted with hl_ble_plat_post */
} hl_ble_ev_type_t;

typedef struct {
    hl_ble_ev_type_t type;
    int status;
    uint16_t conn;
    uint16_t value;
    const uint8_t *data;
    size_t len;
    void (*fn)(void *arg);
    void *arg;
} hl_ble_ev_t;

typedef void (*hl_ble_ev_handler_t)(const hl_ble_ev_t *ev);
/* Copies the current TX characteristic value (upstream s_last_status) into buf; returns its length. */
typedef size_t (*hl_ble_tx_reader_t)(uint8_t *buf, size_t max);

typedef struct {
    const char *name;        /* complete local name, sent in the scan response */
    uint8_t mfg[3];          /* manufacturer data: FF FF <paired> */
    uint16_t itvl_min_ms;    /* 0 = fast default (30-60 ms, like NimBLE's default upstream) */
    uint16_t itvl_max_ms;
} hl_ble_adv_t;

/* Start (or, after hl_ble_plat_stop, resume) the stack. Async: HL_BLE_EV_SYNC follows. 0 on success. */
int hl_ble_plat_start(const char *gap_name, hl_ble_ev_handler_t handler, hl_ble_tx_reader_t tx_reader);
/* Quiesce: stop advertising, drop the link, stop delivering events. The controller stays allocated so a
 * later hl_ble_plat_start resumes without bt_disable/bt_enable (Bouffalo: re-enable after bt_disable is
 * not recommended, it re-allocates). 0 on success. */
int hl_ble_plat_stop(void);
int hl_ble_plat_adv_start(const hl_ble_adv_t *adv);
int hl_ble_plat_adv_stop(void);
int hl_ble_plat_terminate(uint16_t conn);
/* One notification on the TX characteristic to the current link. true when queued to the stack. */
bool hl_ble_plat_notify(uint16_t conn, const uint8_t *data, size_t len);
/* Run fn(arg) on the event task. 0 when queued. */
int hl_ble_plat_post(void (*fn)(void *arg), void *arg);
/* Public identity address, little-endian like NimBLE ble_hs_id_copy_addr. */
bool hl_ble_plat_own_addr(uint8_t addr[6]);
