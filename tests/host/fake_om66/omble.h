/* omble.h -- host stand-in for the ROM BLE stack, and for the radio and event bring-up in front
 * of it. A suite force-includes it, so it takes the place of od_om66_sdk.h too. */
#ifndef OD_TEST_FAKE_OM66_OMBLE_H
#define OD_TEST_FAKE_OM66_OMBLE_H
#define OD_OM66_SDK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
    OB_ERROR_NO_ERR, OB_ERROR_INSUFFICIENT_RESOURCES, OB_ERROR_NO_CONNECTION,
    OB_GAP_EVT_CONNECTED, OB_GAP_EVT_DISCONNECTED, OB_GATT_EVT_MTU_EXCHANGED,
    OB_GATT_EVT_TX_COMPLETE, OB_GATTS_EVT_WRITE_REQ, OB_HANDLE_VALUE_NTF, OB_UUID_16BIT, OB_UUID_128BIT,
    OB_ATT_PROP_READ, OB_ATT_PROP_WRITE, OB_ATT_PROP_WRITE_CMD, OB_ATT_PROP_NTF,
    OB_ADV_ADDR_TYPE_PUBLIC, OB_ADV_PHY_1M, OB_ADV_FILTER_NONE, OB_ADV_CH_ALL,
    OB_ADV_PROP_LEGACY_IND, OB_ADV_PROP_LEGACY_SCAN_IND, ADC_CONTROL_READ_TEMPERATURE
};

typedef struct { const uint8_t *uuid; uint8_t uuid_len, prop, read, write; } ob_gatt_item_t;
typedef struct {
    const uint8_t *uuid;
    uint16_t len, num;
    const ob_gatt_item_t *item;
} ob_gatt_serv_t;
typedef struct { uint8_t *data; uint16_t len; } ob_data_t;
typedef struct {
    uint32_t prim_intv_min, prim_intv_max;
    uint16_t adv_properties;
    uint8_t own_addr_type, prim_ch_map, filter_policy, prim_phy, secd_phy;
    int8_t tx_pwr;
    uint8_t *local_addr;
} ob_adv_param_t;
struct ob_stack_param {
    uint16_t max_connection, max_ext_adv_set, max_att_mtu, max_gatt_serv_num, max_gatt_write_cache;
    bool smp_sc_support;
};
typedef struct {
    uint8_t type;
    uint16_t att_hdl;
    const uint8_t *data;
    int len;
    uint16_t id;
} ob_gatts_hvx_t;
typedef struct { uint16_t att_hdl; const uint8_t *data; uint16_t len; } ob_gatts_evt_write_req_t;
typedef struct {
    struct {
        uint8_t conn_idx;
        struct { struct { uint16_t conn_intv; } conn_params; } connected;
        struct { uint8_t reason; } disconnected;
    } gap;
    struct {
        uint8_t conn_idx;
        struct { uint16_t mtu; } mtu_exchanged;
        struct { uint16_t id; } tx_complete;
        ob_gatts_evt_write_req_t write_req;
    } gatt;
} omble_evt_t;
typedef void (*omble_event_cb_t)(uint16_t evt_id, const omble_evt_t *evt);

extern const uint8_t ob_att_char_def[2], ob_att_cccd_def[2];
uint32_t ob_event_callback_reg(omble_event_cb_t callback);
uint32_t ob_gatts_send_hvx(uint8_t conn, const ob_gatts_hvx_t *hvx);
#define ob_gatts_add_service(service, handle) ((void)(service), *(handle) = 1u, OB_ERROR_NO_ERR)
#define omble_init(param) ((void)(param), OB_ERROR_NO_ERR)
#define ob_gap_addr_set(type, addr) OB_ERROR_NO_ERR
uint32_t ob_gap_adv_start(uint8_t idx, ob_adv_param_t *param, ob_data_t *adv, ob_data_t *scan);
#define ob_gap_adv_stop(idx) OB_ERROR_NO_ERR
uint32_t ob_gap_disconnect(uint8_t conn, uint8_t reason);

struct drv_calib_repair { int16_t temperature, rc_repair_temperature, rf_repair_temperature; };
extern struct drv_calib_repair drv_calib_repair_env;
#define drv_adc_control(what, arg) NULL
#define drv_calib_rf() ((void)0)
#define drv_rf_init() ((void)0)
#define evt_init() ((void)0)
#define evt_timer_init() ((void)0)

#endif
