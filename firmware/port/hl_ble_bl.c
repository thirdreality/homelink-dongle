/*
 * HomeLink-616 P4.2: hl_ble_plat.h on the Bouffalo blestack (Zephyr-derived host) + bl616cl m2s1 controller.
 *
 * - One event task ("hl_ble_ev") delivers every event to the server in order (NimBLE host-task role).
 *   blestack callbacks run on its RX thread; they only copy + queue, never call back into the server.
 * - GATT: Muse service 7fdd3d1c-38ea-46cf-8b46-314ecf5f240c with
 *     RX 4d593029-28a2-4a6e-a1f0-3c2d5e8f9b01  write + write-without-response
 *     TX d75dc4ca-7b2b-4e9c-8f0a-1d2e3f4a5b6c                       read + notify (+ CCC)
 *   (same UUIDs/properties as upstream s_chrs). Registered once; it survives hl_ble_plat_stop.
 * - Stop/start: bt_disable is NOT used (Bouffalo: re-enabling after bt_disable re-allocates, not
 *   recommended). Stop = no new events + adv stop + disconnect; start again = resume + SYNC.
 * - bt_gatt_notify is thread-safe (Bouffalo confirmed 2026-10-29), so notify runs on the caller's task.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <FreeRTOS.h>
#include <task.h>
#include <queue.h>
#include <semphr.h>

#include "bluetooth.h"
#include "conn.h"
#include "gap.h"
#include "gatt.h"
#include "bt_uuid.h"
#include "hci_driver.h"
#include "hci_core.h"
#include "hci_err.h"
#include "btble_lib_api.h"

#include "hl_ble_plat.h"

#define HL_BLE_EV_QUEUE_LEN   16
#define HL_BLE_EV_TASK_WORDS  1024          /* 4 KB, NimBLE host task default; stack_monitor reports usage */
#define HL_BLE_EV_TASK_PRIO   (configMAX_PRIORITIES - 3)
#define HL_BLE_RX_MAX         512           /* one ATT write; MTU <= 247 on this controller */

/* ---- GATT database ------------------------------------------------------------------------------------- */

static ssize_t rx_write(struct bt_conn *conn, const struct bt_gatt_attr *attr, const void *buf, u16_t len,
                        u16_t offset, u8_t flags);
static ssize_t tx_read(struct bt_conn *conn, const struct bt_gatt_attr *attr, void *buf, u16_t len,
                       u16_t offset);
static void tx_ccc_changed(const struct bt_gatt_attr *attr, u16_t value);

#define SVC_UUID BT_UUID_DECLARE_128(BT_UUID_128_ENCODE(0x7fdd3d1c, 0x38ea, 0x46cf, 0x8b46, 0x314ecf5f240cULL))
#define RX_UUID  BT_UUID_DECLARE_128(BT_UUID_128_ENCODE(0x4d593029, 0x28a2, 0x4a6e, 0xa1f0, 0x3c2d5e8f9b01ULL))
#define TX_UUID  BT_UUID_DECLARE_128(BT_UUID_128_ENCODE(0xd75dc4ca, 0x7b2b, 0x4e9c, 0x8f0a, 0x1d2e3f4a5b6cULL))

static struct bt_gatt_attr s_attrs[] = {
    BT_GATT_PRIMARY_SERVICE(SVC_UUID),
    BT_GATT_CHARACTERISTIC(RX_UUID, BT_GATT_CHRC_WRITE | BT_GATT_CHRC_WRITE_WITHOUT_RESP, BT_GATT_PERM_WRITE,
                           NULL, rx_write, NULL),
    BT_GATT_CHARACTERISTIC(TX_UUID, BT_GATT_CHRC_READ | BT_GATT_CHRC_NOTIFY, BT_GATT_PERM_READ, tx_read, NULL,
                           NULL),
    BT_GATT_CCC(tx_ccc_changed, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE),
};
#define TX_VALUE_ATTR (&s_attrs[4])  /* 0 svc, 1 rx decl, 2 rx value, 3 tx decl, 4 tx value, 5 ccc */
static struct bt_gatt_service s_svc = BT_GATT_SERVICE(s_attrs);

/* Same bytes as upstream SVC_UUID (little-endian on air) for the advertising payload. */
static const uint8_t SVC_UUID_LE[16] = {
    0x0c, 0x24, 0x5f, 0xcf, 0x4e, 0x31, 0x46, 0x8b, 0xcf, 0x46, 0xea, 0x38, 0x1c, 0x3d, 0xdd, 0x7f,
};

/* ---- state ------------------------------------------------------------------------------------------- */

static hl_ble_ev_handler_t s_handler;
static hl_ble_tx_reader_t s_tx_reader;
static QueueHandle_t s_q;
static SemaphoreHandle_t s_conn_lock;
static struct bt_conn *s_conn;          /* ref held while connected */
static uint16_t s_conn_id;              /* handle we expose; bumps per connection */
static volatile bool s_running;         /* events flow only while running */
static volatile bool s_enabled;         /* bt_enable done (once per boot) */
static volatile int s_enable_err;
static char s_gap_name[CONFIG_BT_DEVICE_NAME_MAX + 1];

typedef struct {
    hl_ble_ev_t ev;
    uint8_t *owned;   /* heap copy of RX data, freed after delivery */
} hl_q_item_t;

static bool enqueue(const hl_ble_ev_t *ev, uint8_t *owned) {
    if (!s_q) {
        free(owned);
        return false;
    }
    hl_q_item_t it = {.ev = *ev, .owned = owned};
    if (owned) it.ev.data = owned;
    if (xQueueSend(s_q, &it, 0) != pdTRUE) {
        printf("[hl_ble] event queue full, dropped type %d\r\n", (int)ev->type);
        free(owned);
        return false;
    }
    return true;
}

static void post_simple(hl_ble_ev_type_t type, int status, uint16_t value) {
    if (!s_running) return;
    hl_ble_ev_t ev = {.type = type, .status = status, .conn = s_conn_id, .value = value};
    enqueue(&ev, NULL);
}

static void ev_task(void *arg) {
    (void)arg;
    hl_q_item_t it;
    for (;;) {
        if (xQueueReceive(s_q, &it, portMAX_DELAY) != pdTRUE) continue;
        if (s_handler) s_handler(&it.ev);
        free(it.owned);
    }
}

/* ---- blestack callbacks (RX thread): copy + queue only ----------------------------------------------- */

static bool is_le(struct bt_conn *conn, struct bt_conn_info *info) {
    return bt_conn_get_info(conn, info) == 0 && info->type == BT_CONN_TYPE_LE;
}

static void cb_connected(struct bt_conn *conn, u8_t err) {
    struct bt_conn_info info;
    if (!is_le(conn, &info)) return;
    if (!err) {
        xSemaphoreTake(s_conn_lock, portMAX_DELAY);
        if (s_conn) bt_conn_unref(s_conn);
        s_conn = bt_conn_ref(conn);
        s_conn_id = (uint16_t)((s_conn_id + 1) & 0x7FFF);
        xSemaphoreGive(s_conn_lock);
        if (!s_running) {   /* stopped: refuse the link */
            bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
            return;
        }
    }
    post_simple(HL_BLE_EV_CONNECT, err, 0);
}

static void cb_disconnected(struct bt_conn *conn, u8_t reason) {
    struct bt_conn_info info;
    if (!is_le(conn, &info)) return;
    xSemaphoreTake(s_conn_lock, portMAX_DELAY);
    bool ours = (s_conn == conn);
    if (ours) {
        bt_conn_unref(s_conn);
        s_conn = NULL;
    }
    xSemaphoreGive(s_conn_lock);
    if (ours) post_simple(HL_BLE_EV_DISCONNECT, reason, 0);
}

static struct bt_conn_cb s_conn_cb = {
    .connected = cb_connected,
    .disconnected = cb_disconnected,
};

static void cb_mtu(struct bt_conn *conn, int mtu) {
    if (conn != s_conn) return;
    post_simple(HL_BLE_EV_MTU, 0, (uint16_t)mtu);
}

static void tx_ccc_changed(const struct bt_gatt_attr *attr, u16_t value) {
    (void)attr;
    post_simple(HL_BLE_EV_SUBSCRIBE, 0, (value & BT_GATT_CCC_NOTIFY) ? 1 : 0);
}

static ssize_t rx_write(struct bt_conn *conn, const struct bt_gatt_attr *attr, const void *buf, u16_t len,
                        u16_t offset, u8_t flags) {
    (void)attr; (void)flags;
    if (!s_running || conn != s_conn) return BT_GATT_ERR(BT_ATT_ERR_UNLIKELY);
    if (offset != 0) return BT_GATT_ERR(BT_ATT_ERR_INVALID_OFFSET);
    if (len == 0) return 0;
    if (len > HL_BLE_RX_MAX) return BT_GATT_ERR(BT_ATT_ERR_INSUFFICIENT_RESOURCES);
    uint8_t *copy = malloc(len);
    if (!copy) return BT_GATT_ERR(BT_ATT_ERR_INSUFFICIENT_RESOURCES);
    memcpy(copy, buf, len);
    hl_ble_ev_t ev = {.type = HL_BLE_EV_RX, .conn = s_conn_id, .len = len};
    if (!enqueue(&ev, copy)) return BT_GATT_ERR(BT_ATT_ERR_INSUFFICIENT_RESOURCES);
    return len;
}

static ssize_t tx_read(struct bt_conn *conn, const struct bt_gatt_attr *attr, void *buf, u16_t len,
                       u16_t offset) {
    uint8_t val[64];
    size_t n = (s_running && s_tx_reader) ? s_tx_reader(val, sizeof val) : 0;
    return bt_gatt_attr_read(conn, attr, buf, len, offset, val, (u16_t)n);
}

/* ---- enable (once per boot) ------------------------------------------------------------------------- */

static void cb_ready(int err) {
    s_enable_err = err;
    if (err) {
        printf("[hl_ble] bt_enable callback err=%d\r\n", err);
        return;
    }
    bt_conn_cb_register(&s_conn_cb);
    bt_gatt_register_mtu_callback(cb_mtu);
    int rc = bt_gatt_service_register(&s_svc);
    if (rc) printf("[hl_ble] gatt service register rc=%d\r\n", rc);
    if (s_gap_name[0]) bt_set_name(s_gap_name);
    s_enabled = true;
    post_simple(HL_BLE_EV_SYNC, 0, 0);
}

static void enable_task(void *arg) {
    (void)arg;
    btble_controller_init(configMAX_PRIORITIES - 1);  /* as SDK examples/wifi/coex/wifi_ble */
    hci_driver_init();
    int err = bt_enable(cb_ready);
    if (err) {
        s_enable_err = err;
        printf("[hl_ble] bt_enable returned %d\r\n", err);
    }
    vTaskDelete(NULL);
}

/* ---- hl_ble_plat.h ----------------------------------------------------------------------------------- */

int hl_ble_plat_start(const char *gap_name, hl_ble_ev_handler_t handler, hl_ble_tx_reader_t tx_reader) {
    if (!handler) return -1;
    if (s_enable_err) return -2;  /* a failed enable is final for this boot */
    s_handler = handler;
    s_tx_reader = tx_reader;
    snprintf(s_gap_name, sizeof s_gap_name, "%s", gap_name ? gap_name : "");
    if (!s_conn_lock) s_conn_lock = xSemaphoreCreateMutex();
    if (!s_q) {
        s_q = xQueueCreate(HL_BLE_EV_QUEUE_LEN, sizeof(hl_q_item_t));
        if (!s_q || !s_conn_lock) return -3;
        if (xTaskCreate(ev_task, "hl_ble_ev", HL_BLE_EV_TASK_WORDS, NULL, HL_BLE_EV_TASK_PRIO, NULL) != pdPASS)
            return -4;
    }
    s_running = true;
    if (s_enabled) {  /* resume after hl_ble_plat_stop */
        if (s_gap_name[0]) bt_set_name(s_gap_name);
        post_simple(HL_BLE_EV_SYNC, 0, 0);
        return 0;
    }
    static bool enabling;
    if (enabling) return 0;
    enabling = true;
    if (xTaskCreate(enable_task, "hl_ble_on", 1024, NULL, configMAX_PRIORITIES - 2, NULL) != pdPASS) {
        enabling = false;
        s_running = false;
        return -5;
    }
    return 0;
}

int hl_ble_plat_stop(void) {
    s_running = false;
    if (!s_enabled) return 0;
    bt_le_adv_stop();
    xSemaphoreTake(s_conn_lock, portMAX_DELAY);
    struct bt_conn *c = s_conn ? bt_conn_ref(s_conn) : NULL;
    xSemaphoreGive(s_conn_lock);
    if (c) {
        bt_conn_disconnect(c, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
        bt_conn_unref(c);
    }
    return 0;
}

int hl_ble_plat_adv_start(const hl_ble_adv_t *a) {
    if (!s_enabled || !s_running || !a || !a->name) return -1;
    static uint8_t flags;
    static uint8_t mfg[3];
    static char name[CONFIG_BT_DEVICE_NAME_MAX + 1];
    flags = BT_LE_AD_GENERAL | BT_LE_AD_NO_BREDR;
    memcpy(mfg, a->mfg, sizeof mfg);
    snprintf(name, sizeof name, "%s", a->name);
    struct bt_data ad[] = {
        BT_DATA(BT_DATA_FLAGS, &flags, 1),
        BT_DATA(BT_DATA_UUID128_ALL, SVC_UUID_LE, 16),
        BT_DATA(BT_DATA_MANUFACTURER_DATA, mfg, 3),
    };
    struct bt_data sd[] = {
        BT_DATA(BT_DATA_NAME_COMPLETE, name, strlen(name)),
    };
    struct bt_le_adv_param p = {
        .id = BT_ID_DEFAULT,
        .options = BT_LE_ADV_OPT_CONNECTABLE | BT_LE_ADV_OPT_ONE_TIME,
        .interval_min = BT_GAP_ADV_FAST_INT_MIN_1,  /* 30 ms: NimBLE default used upstream during setup */
        .interval_max = BT_GAP_ADV_FAST_INT_MAX_1,  /* 60 ms */
    };
    if (a->itvl_min_ms) {
        p.interval_min = (uint16_t)((uint32_t)a->itvl_min_ms * 1000 / 625);
        p.interval_max = (uint16_t)((uint32_t)(a->itvl_max_ms ? a->itvl_max_ms : a->itvl_min_ms) * 1000 / 625);
    }
    return bt_le_adv_start(&p, ad, ARRAY_SIZE(ad), sd, ARRAY_SIZE(sd));
}

int hl_ble_plat_adv_stop(void) {
    if (!s_enabled) return 0;
    return bt_le_adv_stop();
}

int hl_ble_plat_terminate(uint16_t conn) {
    if (!s_enabled) return -1;
    xSemaphoreTake(s_conn_lock, portMAX_DELAY);
    struct bt_conn *c = (s_conn && conn == s_conn_id) ? bt_conn_ref(s_conn) : NULL;
    xSemaphoreGive(s_conn_lock);
    if (!c) return -2;
    int rc = bt_conn_disconnect(c, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
    bt_conn_unref(c);
    return rc;
}

bool hl_ble_plat_notify(uint16_t conn, const uint8_t *data, size_t len) {
    if (!s_enabled || !s_running || len > 0xFFFF) return false;
    xSemaphoreTake(s_conn_lock, portMAX_DELAY);
    struct bt_conn *c = (s_conn && conn == s_conn_id) ? bt_conn_ref(s_conn) : NULL;
    xSemaphoreGive(s_conn_lock);
    if (!c) return false;
    int rc = bt_gatt_notify(c, TX_VALUE_ATTR, data, (u16_t)len);
    bt_conn_unref(c);
    return rc == 0;
}

int hl_ble_plat_post(void (*fn)(void *arg), void *arg) {
    if (!fn || !s_running) return -1;
    hl_ble_ev_t ev = {.type = HL_BLE_EV_CALL, .fn = fn, .arg = arg};
    return enqueue(&ev, NULL) ? 0 : -1;
}

bool hl_ble_plat_own_addr(uint8_t addr[6]) {
    if (!s_enabled) return false;
    bt_addr_le_t a;
    bt_get_local_public_address(&a);
    memcpy(addr, a.a.val, 6);
    return true;
}
