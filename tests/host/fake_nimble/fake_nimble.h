/* fake_nimble.h -- what targets/esp32-idf/ble/od_ble_nimble.cpp uses of NimBLE. The suite supplies
 * the advertising calls and starts the host; the rest does nothing. */
#ifndef OD_TEST_FAKE_NIMBLE_H
#define OD_TEST_FAKE_NIMBLE_H

#include <stdint.h>

typedef struct { uint8_t type; } ble_uuid_t;
typedef struct { ble_uuid_t u; uint16_t value; } ble_uuid16_t;
typedef struct { ble_uuid_t u; uint8_t value[16]; } ble_uuid128_t;
#define BLE_UUID16_INIT(v) { { 16 }, (v) }
#define BLE_UUID128_INIT(...) { { 128 }, { __VA_ARGS__ } }

enum {
    BLE_HS_EAGAIN = 1, BLE_HS_EALREADY = 2, BLE_HS_ENOMEM = 6, BLE_HS_ENOTCONN = 7,
    BLE_HS_CONN_HANDLE_NONE = 0xFFFF, BLE_HS_FOREVER = 0x7FFFFFFF, BLE_HS_IO_NO_INPUT_OUTPUT = 3,
    BLE_HS_ADV_F_DISC_GEN = 2, BLE_HS_ADV_F_BREDR_UNSUP = 4, BLE_SM_PAIR_KEY_DIST_ENC = 1,
    BLE_ERR_REM_USER_CONN_TERM = 0x13, BLE_OWN_ADDR_PUBLIC = 0, BLE_ADDR_PUBLIC = 0,
    BLE_ADDR_RANDOM = 1, BLE_GAP_CONN_MODE_UND = 2, BLE_GAP_DISC_MODE_GEN = 2,
    BLE_GAP_LE_PHY_2M_MASK = 2, BLE_GAP_REPEAT_PAIRING_RETRY = 1,
    BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN = 13, BLE_ATT_ERR_UNLIKELY = 14,
    BLE_ATT_ERR_INSUFFICIENT_RES = 17,
    BLE_GATT_SVC_TYPE_PRIMARY = 1, BLE_GATT_ACCESS_OP_READ_CHR = 0, BLE_GATT_ACCESS_OP_WRITE_CHR = 1,
    BLE_GATT_CHR_F_READ = 2, BLE_GATT_CHR_F_WRITE_NO_RSP = 4, BLE_GATT_CHR_F_WRITE = 8,
    BLE_GATT_CHR_F_NOTIFY = 16
};
enum {
    BLE_GAP_EVENT_CONNECT, BLE_GAP_EVENT_DISCONNECT, BLE_GAP_EVENT_SUBSCRIBE, BLE_GAP_EVENT_MTU,
    BLE_GAP_EVENT_PHY_UPDATE_COMPLETE, BLE_GAP_EVENT_CONN_UPDATE, BLE_GAP_EVENT_NOTIFY_TX,
    BLE_GAP_EVENT_IDENTITY_RESOLVED, BLE_GAP_EVENT_NOTIFY_RX, BLE_GAP_EVENT_SCAN_REQ_RCVD,
    BLE_GAP_EVENT_REPEAT_PAIRING, BLE_GAP_EVENT_ENC_CHANGE, BLE_GAP_EVENT_PASSKEY_ACTION,
    BLE_GAP_EVENT_ADV_COMPLETE
};

struct os_mbuf { uint16_t len; };
#define OS_MBUF_PKTLEN(om) ((om)->len)
struct ble_gatt_access_ctxt { uint8_t op; struct os_mbuf *om; };
struct ble_gatt_dsc_def;
struct ble_gatt_chr_def {
    const ble_uuid_t *uuid;
    int (*access_cb)(uint16_t, uint16_t, struct ble_gatt_access_ctxt *, void *);
    void *arg;
    struct ble_gatt_dsc_def *descriptors;
    uint16_t flags;
    uint8_t min_key_size;
    uint16_t *val_handle;
};
struct ble_gatt_svc_def {
    uint8_t type;
    const ble_uuid_t *uuid;
    const struct ble_gatt_svc_def **includes;
    const struct ble_gatt_chr_def *characteristics;
};

typedef struct { uint8_t type, val[6]; } ble_addr_t;
struct ble_gap_conn_desc { ble_addr_t peer_id_addr; uint16_t conn_handle, conn_itvl; };
struct ble_gap_event {
    uint8_t type;
    struct { int status; uint16_t conn_handle; } connect, enc_change;
    struct { int reason; struct ble_gap_conn_desc conn; } disconnect;
    struct { uint16_t conn_handle, attr_handle; uint8_t cur_notify; } subscribe;
    struct { uint16_t conn_handle; } mtu, phy_updated, conn_update, identity_resolved, notify_rx,
        repeat_pairing;
    struct { int status; uint16_t conn_handle, attr_handle; uint8_t indication; } notify_tx;
    struct { struct { uint8_t action; } params; } passkey;
};
typedef int ble_gap_event_fn(struct ble_gap_event *, void *);
struct ble_gap_adv_params { uint8_t conn_mode, disc_mode; uint16_t itvl_min, itvl_max; };
struct ble_gap_upd_params {
    uint16_t itvl_min, itvl_max, latency, supervision_timeout, min_ce_len, max_ce_len;
};
struct ble_hs_adv_fields {
    uint8_t flags;
    uint8_t *name; uint8_t name_len; unsigned name_is_complete : 1;
    uint8_t *mfg_data; uint8_t mfg_data_len;
    const ble_uuid16_t *uuids16; uint8_t num_uuids16; unsigned uuids16_is_complete : 1;
};
struct ble_hs_cfg {
    void (*sync_cb)(void);
    void (*reset_cb)(int);
    unsigned sm_io_cap, sm_bonding, sm_mitm, sm_sc, sm_our_key_dist, sm_their_key_dist;
};
inline struct ble_hs_cfg ble_hs_cfg;
inline bool fake_nimble_link;   /* the stack holds a record of a connection */

void nimble_port_freertos_init(void (*host_task)(void *));
int ble_gap_adv_start(uint8_t own_addr_type, const ble_addr_t *peer, int32_t duration_ms,
                      const struct ble_gap_adv_params *params, ble_gap_event_fn *cb, void *arg);
int ble_gap_adv_stop(void);

#define CONFIG_BT_NIMBLE_MAX_CONNECTIONS 1
struct ble_npl_event { void (*run)(ble_npl_event *); };
struct ble_npl_eventq { ble_npl_event *pending; };
inline ble_npl_eventq *nimble_port_get_dflt_eventq() {
    static ble_npl_eventq queue{};
    return &queue;
}
inline void ble_npl_event_init(ble_npl_event *e, void (*run)(ble_npl_event *), void *) { e->run = run; }
inline void ble_npl_event_deinit(ble_npl_event *) {}
inline void ble_npl_eventq_put(ble_npl_eventq *q, ble_npl_event *e) { q->pending = e; }
inline void fake_run_pending() {
    auto *q = nimble_port_get_dflt_eventq();
    auto *event = q->pending;
    q->pending = nullptr;
    if (event) event->run(event);
}
inline int nimble_port_init() { return 0; }
inline int nimble_port_stop() { return 0; }
inline void nimble_port_run() {}
inline void nimble_port_deinit() {}
inline void nimble_port_freertos_deinit() {}
inline bool fake_nimble_synced = true;
inline int ble_hs_synced() { return fake_nimble_synced; }
inline void ble_svc_gap_init() {}
inline void ble_svc_gatt_init() {}
inline int ble_svc_gap_device_name_set(const char *) { return 0; }
inline int fake_nimble_fields_rc;
inline bool fake_nimble_fields_set;   /* the radio holds the advertised data */
inline int ble_gap_adv_set_fields(const struct ble_hs_adv_fields *)
{
    fake_nimble_fields_set = fake_nimble_fields_rc == 0;
    return fake_nimble_fields_rc;
}
inline int ble_gap_adv_rsp_set_fields(const struct ble_hs_adv_fields *) { return 0; }
inline int ble_gap_conn_find(uint16_t, struct ble_gap_conn_desc *)
{
    return fake_nimble_link ? 0 : BLE_HS_ENOTCONN;
}
inline int ble_gap_terminate(uint16_t, uint8_t) { return fake_nimble_link ? 0 : BLE_HS_ENOTCONN; }
inline int ble_gap_update_params(uint16_t, const struct ble_gap_upd_params *) { return 0; }
inline int ble_gap_set_prefered_le_phy(uint16_t, uint8_t, uint8_t, uint16_t) { return 0; }
inline int ble_gap_set_data_len(uint16_t, uint16_t, uint16_t) { return 0; }
inline int ble_gap_read_le_phy(uint16_t, uint8_t *, uint8_t *) { return BLE_HS_ENOTCONN; }
inline uint16_t ble_att_mtu(uint16_t) { return 0; }
inline int ble_att_set_preferred_mtu(uint16_t) { return 0; }
inline int ble_gatts_count_cfg(const struct ble_gatt_svc_def *) { return 0; }
inline int ble_gatts_add_svcs(const struct ble_gatt_svc_def *) { return 0; }
inline int ble_gatts_notify_custom(uint16_t, uint16_t, struct os_mbuf *) { return 0; }
inline struct os_mbuf *ble_hs_mbuf_from_flat(const void *, uint16_t) { return nullptr; }
inline int ble_hs_mbuf_to_flat(const struct os_mbuf *, void *, uint16_t, uint16_t *) { return 1; }
inline int os_mbuf_append(struct os_mbuf *, const void *, uint16_t) { return 0; }
inline int ble_hs_id_copy_addr(uint8_t, uint8_t *, int *) { return 0; }
inline int ble_hs_id_infer_auto(int, uint8_t *type) { *type = BLE_OWN_ADDR_PUBLIC; return 0; }
inline int ble_hs_util_ensure_addr(int) { return 0; }
inline int ble_store_util_delete_peer(const ble_addr_t *) { return 0; }

#endif
