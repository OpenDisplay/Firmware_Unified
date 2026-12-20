#ifndef OD_TLSR_SDK_H
#define OD_TLSR_SDK_H

#include <stdint.h>

typedef uint8_t u8, ble_sts_t;
typedef uint16_t u16;
typedef uint32_t u32;
typedef struct {
    u16 count, permissions, uuid_len, len;
    u8 *uuid, *value;
    int (*write)(void *);
    int (*read)(void *);
} attribute_t;
typedef struct {
    u16 l2capLen;
    u8 opcode, value, tail[244];
} rf_packet_att_write_t;
typedef struct { u16 connHandle, peer_MTU, effective_MTU; } gap_gatt_mtuSizeExchangeEvt_t;

enum {
    BLE_SUCCESS, LL_ERR_TX_FIFO_NOT_ENOUGH, GATT_ERR_DATA_PENDING_DUE_TO_SERVICE_DISCOVERY_BUSY,
    LL_ERR_CONNECTION_NOT_ESTABLISH, BLT_EV_FLAG_CONNECT, BLT_EV_FLAG_TERMINATE,
    BLT_EV_FLAG_SUSPEND_EXIT, BLS_LINK_STATE_CONN, GATT_UUID_PRIMARY_SERVICE,
    GATT_UUID_CHARACTER, GATT_UUID_CLIENT_CHAR_CFG, SERVICE_UUID_GENERIC_ACCESS,
    SERVICE_UUID_GENERIC_ATTRIBUTE, GATT_UUID_DEVICE_NAME, GATT_UUID_APPEARANCE,
    GATT_UUID_PERI_CONN_PARAM, GATT_UUID_SERVICE_CHANGE, GAP_APPEARE_UNKNOWN,
    CHAR_PROP_READ, CHAR_PROP_WRITE, CHAR_PROP_WRITE_WITHOUT_RSP, CHAR_PROP_NOTIFY,
    CHAR_PROP_INDICATE, ATT_PERMISSIONS_READ, ATT_PERMISSIONS_RDWR,
    DT_COMPLETE_LIST_16BIT_SERVICE_UUID, DT_FLAGS, DT_COMPLETE_LOCAL_NAME,
    DT_MANUFACTURER_SPECIFIC_DATA, SUSPEND_DISABLE, SUSPEND_ADV, SUSPEND_CONN,
    DEEPSLEEP_RETENTION_ADV, BLS_CONN_HANDLE = 64, GAP_EVT_ATT_EXCHANGE_MTU = 16,
    GAP_EVT_MASK_ATT_EXCHANGE_MTU = 1 << GAP_EVT_ATT_EXCHANGE_MTU
};

#define _attribute_ram_code_
#define U16_LO(x) ((x) & 255)
#define U16_HI(x) ((x) >> 8)
void bls_att_setAttributeTable(u8 *table);
void bls_app_registerEventCallback(int event, void (*cb)(u8, u8 *, int));
void blc_gap_registerHostEventHandler(int (*cb)(u32, u8 *, int));
void blc_gap_setEventMask(u32 mask);
void blc_att_setRxMtuSize(u16 mtu);
u8 blc_ll_getCurrentState(void);
ble_sts_t blc_gatt_pushHandleValueNotify(u16 conn, u16 handle, u8 *data, u16 len);
void bls_pm_setSuspendMask(u16 mask);
void bls_ll_terminateConnection(u8 reason);
#define HCI_ERR_REMOTE_USER_TERM_CONN 19

#define bls_l2cap_requestConnParamUpdate(...) ((void)0)
#define bls_ll_setAdvData(...) ((void)0)
#define bls_ll_setAdvInterval(...) ((void)0)
#define blc_ll_initBasicMCU() ((void)0)
#define blc_ll_initStandby_module(...) ((void)0)
#define blc_ll_initAdvertising_module(...) ((void)0)
#define blc_ll_initConnection_module() ((void)0)
#define blc_ll_initSlaveRole_module() ((void)0)
#define blc_gap_peripheral_init() ((void)0)
#define blc_l2cap_register_handler(...) ((void)0)
#define blc_smp_setSecurityLevel(...) ((void)0)
#define bls_ll_setAdvParam(...) ((void)0)
#define bls_ll_setScanRspData(p, n) ((void)(p))
#define bls_ll_setAdvEnable(...) ((void)0)
#define rf_set_power_level_index(...) ((void)0)
#define blc_ll_initPowerManagement_module() ((void)0)
#define blc_pm_setDeepsleepRetentionType(...) ((void)0)
#define blc_pm_setDeepsleepRetentionThreshold(...) ((void)0)
#define blc_pm_setDeepsleepRetentionEarlyWakeupTiming(...) ((void)0)
#define blc_app_checkControllerHostInitialization() ((void)0)
#define blc_app_loadCustomizedParameters_deepRetn() ((void)0)
#define blc_ll_recoverDeepRetention() ((void)0)
#endif
