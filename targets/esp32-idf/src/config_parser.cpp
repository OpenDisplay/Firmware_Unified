#include "config_parser.h"
#include "od_action.h"
#include "od_hal_time.h"
#include "od_controller_esp.h"
#include "od_sd_esp.h"
#include "display_service.h"
#include "factory_config.h"
#include "structs.h"
#include "od_log.h"
#include "encryption_state.h"
#include "od_cfg_index.h"
#include "od_cfg_policy.h"
#include "od_config_read.h"
#include "od_claim_mode.h"
#include "od_sec2.h"
#include "power_latch.h"
#include "od_slideshow.h"
#include "od_slideshow_esp.h"
#include "opendisplay_structs.h"
#include "wifi_service.h"  // OPENDISPLAY_HAS_WIFI + lanActivePort()/lanTlsEnabled()

#include <stdio.h>
#include <string.h>

/* ESP32: config lives in NVS. Shared core owns the record framing, bounds, CRC and outcomes;
 * this file supplies the workspace and applies target-specific runtime state. */
#include "od_config_store.h"
#if OD_LOG_EFFECTIVE_LEVEL >= OD_LOG_DEBUG
#include "esp_netif.h"
#endif
#ifndef DEVICE_FLAG_PWR_PIN
#define DEVICE_FLAG_PWR_PIN (1 << 0)
#define DEVICE_FLAG_XIAOINIT (1 << 1)
#define DEVICE_FLAG_WS_PP_INIT (1 << 2)
#define DEVICE_FLAG_BATTERY_LATCH (1 << 3)
#define DEVICE_FLAG_PWR_LATCH_DFF (1 << 4)
#define DEVICE_FLAG_NM420_INIT (1 << 5)
#endif
void nm420_init();
void sleepHoldBoot();
void m5paper_init();

extern struct od_config globalConfig;
extern uint8_t activeLedInstance;
extern char wifiSsid[33];
extern char wifiPassword[62];
extern uint8_t wifiEncryptionType;
extern bool wifiConfigured;
extern char wifiServerUrl[65];
extern uint16_t wifiServerPort;
// extern bool wifiServerConfigured;  // dead -- see the 0x26 wifi_config parse
#if OD_LOG_EFFECTIVE_LEVEL >= OD_LOG_DEBUG
extern bool wifiConnected;
extern bool wifiInitialized;
#endif

void xiaoinit();
void powerDownExternalFlashFromConfig(void);
void ws_pp_init();
extern bool encryptionInitialized;

// Defined in main.h (the single-inclusion globals header), so it needs an extern
// here rather than an include -- main.h may not be included twice.
#include "od_config_asm.h"
#include "od_config_tlv.h"
extern struct od_config_asm g_configAsm;

void resetChunkedWriteState(void) {
    /* One line now: the state it clears is shared/core's. Kept as a named primitive because
     * abortToKnownState() and session_guard.cpp call it, and routing every teardown through one
     * function is what stopped three call sites each zeroing a different subset. */
    od_config_asm_reset(&g_configAsm);
}

bool initConfigStorage(){
    return od_config_store_init() == OD_CONFIG_STORE_OK;
}

void formatConfigStorage(){
    (void)od_config_store_clear();
}

// See getConfigScratch() in config_parser.h for the sharing contract. Replaces a
// per-consumer 4 KB buffer each in loadGlobalConfig (static), hasValidStoredConfig
// (static) and handleReadConfig (stack -- a 4 KB spike on the loop task).
static uint8_t configScratch[OD_CONFIG_MAX_SIZE];

uint8_t* getConfigScratch(void) {
    return configScratch;
}

/* Static because it is 4 KB. Config writes and the SEC2 policy's own rewrites (which borrow it
 * through od_claim_app_workspace()) are serialised on the loop task. */
static uint8_t s_workspace[OD_CONFIG_STORE_MAX_RECORD];

bool saveConfig(uint8_t* configData, uint32_t len){
    const bool sdActive = od_sd_esp_transaction_active();
    if (sdActive || !od_sd_esp_quiesce()) {
        od_config_store_set_save_error(sdActive ? OD_ERR_CONFIG_WRITE_BUSY : OD_ERR_CONFIG_WRITE_FAILED);
        return false;
    }
    /* Header at offset 0, payload after it, written to the medium as one span. The
     * factory-provisioning caller passes a flash pointer, which is copied in here. Every store
     * meets the SEC2 rules (secrets need a key, the 0x27 key field), the factory embed
     * included. */
    return od_cfg_policy_save(s_workspace, sizeof(s_workspace), configData, len)
           == OD_CONFIG_STORE_OK;
}

uint8_t* getConfigWorkspace(uint32_t* cap) {
    *cap = (uint32_t)sizeof(s_workspace);
    return s_workspace;
}

bool clearStoredConfig(void) {
    if (!od_sd_esp_quiesce()) return false;
    /* SECURITY_V2 10.6: a claimed device keeps 0x27 at rest; the policy decides. */
    if (od_cfg_policy_clear_store() != OD_CONFIG_STORE_OK) {
        return false;
    }
    // Shutdown needs the current panel pin assignments and controller.
    if (epdSessionIsWarm()) {
        epdSessionForceOff();
    }
#if OD_CAP_SLIDESHOW
    const bool latch = powerLatchConfigured();
#endif
    // Queued clears and writes consult the live 0x27 until the policy reload runs.
    const auto security = globalConfig.security;
    const bool securityLoaded = globalConfig.security_loaded;
    od_config_reset(&globalConfig);
    if (od_sec2_state() == OD_SEC2_CLAIMED) {
        globalConfig.security = security;
        globalConfig.security_loaded = securityLoaded;
    }
    od_sd_esp_reload();
    (void)od_cfg_index_build();
    od_action_reload(od_hal_uptime_ms());
#if OD_CAP_SLIDESHOW
    if (latch) (void)slideshowSaveCursor();
#endif
    wifiConfigured = false;
    wifiSsid[0] = '\0';
    wifiPassword[0] = '\0';
    wifiEncryptionType = 0;
    return true;
}

bool loadConfig(uint8_t* configData, uint32_t* len){
    return od_config_store_load(configData, len) == OD_CONFIG_STORE_OK;
}

bool hasValidStoredConfig(void) {
    /* No presence probe: "valid" here means the magic and the CRC hold, which only a full
     * load can answer, and loadConfig() already returns false when nothing is stored. */
    uint32_t len = OD_CONFIG_MAX_SIZE;
    return loadConfig(getConfigScratch(), &len);
}

/* Two checksums used to live here and neither does now: the toolbox CRC-16/CCITT moved to
 * shared/core/od_config_tlv, and the storage record's CRC-32 to shared/core/od_config_store.
 * A local copy of a promoted function is dead code that still compiles, and the next edit to
 * one of them is the drift this repo exists to prevent. */

/* The WiFi side effects. Deliberately NOT promoted (shared/core/od_config.h): the credential
 * copies and the server_host numeric-IP coercion are LAN-transport behaviour on the one target
 * that has a LAN transport, not config parsing. od_config stores the 0x26 packet verbatim; this
 * turns it into what the listener needs, and runs once per load rather than once per packet.
 */
static void applyWifiConfig(const struct WifiConfig &wc) {
    memcpy(wifiSsid, wc.ssid, sizeof(wc.ssid));
    wifiSsid[32] = '\0';
    uint8_t ssidLen = 0;
    while (ssidLen < 32 && wifiSsid[ssidLen] != '\0') ssidLen++;

    // password_ext continues a password that fills all 32 bytes; a shorter one ends before it.
    memcpy(wifiPassword, wc.password, sizeof(wc.password));
    memcpy(wifiPassword + sizeof(wc.password), wc.password_ext, sizeof(wc.password_ext));
    wifiPassword[sizeof(wifiPassword) - 1] = '\0';
    uint8_t passwordLen = (uint8_t)strlen(wifiPassword);

    wifiEncryptionType = wc.encryption_type;

    memcpy(wifiServerUrl, wc.server_host, 64);
    wifiServerUrl[64] = '\0';

    bool isStringFormat = false;
    for (int i = 0; i < 64; i++) {
        if (wifiServerUrl[i] == '\0') {
            isStringFormat = true;
            break;
        }
        if (i > 0 && wifiServerUrl[i] < 32 && wifiServerUrl[i] != '\0') {
            break;
        }
    }

    if (!isStringFormat && wifiServerUrl[4] == '\0' &&
        (wifiServerUrl[0] != 0 || wifiServerUrl[1] != 0 ||
         wifiServerUrl[2] != 0 || wifiServerUrl[3] != 0)) {
        uint8_t ip[4];
        ip[0] = wc.server_host[0];
        ip[1] = wc.server_host[1];
        ip[2] = wc.server_host[2];
        ip[3] = wc.server_host[3];
        snprintf(wifiServerUrl, 65, "%d.%d.%d.%d", ip[0], ip[1], ip[2], ip[3]);
        od_log_debug("Converted numeric IP to string: \"%s\"", wifiServerUrl);
    } else if (!isStringFormat && wifiServerUrl[0] != '\0') {
        uint32_t ipNum = (uint32_t)wc.server_host[0] |
                        ((uint32_t)wc.server_host[1] << 8) |
                        ((uint32_t)wc.server_host[2] << 16) |
                        ((uint32_t)wc.server_host[3] << 24);
        uint8_t ip[4];
        ip[0] = (ipNum >> 24) & 0xFF;
        ip[1] = (ipNum >> 16) & 0xFF;
        ip[2] = (ipNum >> 8) & 0xFF;
        ip[3] = ipNum & 0xFF;
        snprintf(wifiServerUrl, 65, "%d.%d.%d.%d", ip[0], ip[1], ip[2], ip[3]);
        od_log_debug("Converted 32-bit integer to IP string: \"%s\"", wifiServerUrl);
    }

    // server_port is the one BIG-ENDIAN field in WifiConfig; read it byte-wise
    // (former reserved[64]=MSB, reserved[65]=LSB).
    wifiServerPort = (uint16_t)(((uint16_t)((const uint8_t*)&wc.server_port)[0] << 8) |
                                ((const uint8_t*)&wc.server_port)[1]);
    if (wifiServerPort == 0) {
        wifiServerPort = 2446;
    }

    // wifiServerConfigured is dead: it was only ever read by the log
    // lines that used to sit here. It described the old "tag pushes to
    // an upload server" model, but the LAN transport inverted that --
    // the device listens and the host connects to it, so server_host
    // gates nothing. server_host stays part of the 0x26 wire format.
    //
    // Report the endpoint the LAN listener will actually bind, not just
    // the raw config field: the TLS-PSK channel runs on server_port + 1
    // and there is no config entry for it.
#ifdef OPENDISPLAY_HAS_WIFI
    od_log_debug("LAN: %s on port %u (server_port %u)",
                 lanTlsEnabled() ? "TLS-PSK" : "plaintext",
                 (unsigned)lanActivePort(), (unsigned)wifiServerPort);
#else
    od_log_debug("LAN: transport not compiled in (server_port %u)", (unsigned)wifiServerPort);
#endif
    wifiConfigured = true;
    od_log_info("=== WiFi Configuration Loaded ===");
    // Do NOT log the SSID or password (credentials). Presence/length only.
    od_log_debug("SSID: (set, %u chars)", ssidLen);
    od_log_debug("Password: %s", passwordLen > 0 ? "(set)" : "(empty)");
    const char* encTypeStr = "Unknown";
    switch (wifiEncryptionType) {
        case 0x00: encTypeStr = "None (Open)"; break;
        case 0x01: encTypeStr = "WEP"; break;
        case 0x02: encTypeStr = "WPA"; break;
        case 0x03: encTypeStr = "WPA2"; break;
        case 0x04: encTypeStr = "WPA3"; break;
    }
    od_log_debug("Encryption Type: 0x%02X (%s)", wifiEncryptionType, encTypeStr);
    od_log_debug("SSID length: %u bytes", ssidLen);
    od_log_debug("Password length: %u bytes", passwordLen);
    od_log_debug("WiFi configured: true");
}

static void logWifiRuntimeState() {
#if OD_LOG_EFFECTIVE_LEVEL >= OD_LOG_DEBUG
    if ((globalConfig.system_config.communication_modes & OD_COMM_MODE_WIFI) == 0u) {
        return;
    }
    if (!wifiConfigured) {
        od_log_debug("WiFi Status: Configured but not loaded");
        return;
    }
    if (!wifiInitialized) {
        od_log_debug("WiFi Status: Not initialized");
        return;
    }
    if (!wifiConnected) {
        od_log_debug("WiFi Status: Disconnected");
        return;
    }

    char ipStr[16] = "?";
    esp_netif_t* sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    esp_netif_ip_info_t ipInfo;
    if (sta != nullptr && esp_netif_get_ip_info(sta, &ipInfo) == ESP_OK) {
        snprintf(ipStr, sizeof(ipStr), IPSTR, IP2STR(&ipInfo.ip));
    }
    od_log_debug("WiFi Status: Connected (IP: %s)", ipStr);
#endif
}

static bool s_configLoaded;
enum class ConfigReload { None, Policy, Purge };
static ConfigReload s_reload;

/* THE PER-PACKET SWITCH IS GONE, and that is the promotion. It spelled out the instance caps
 * eight times, the DataExtended terminators once more, and the zero-key rule once -- each an
 * independent chance to compare against the wrong bound or normalise nothing. Storage now
 * happens once in shared/core/od_config.c, against the same aggregate every target keeps, and
 * what is left here is this target's own: the LED re-detect, the WiFi apply, and target-specific
 * configuration/runtime detail. Shared parsing reports its own outcomes directly.
 */
static bool applyStoredConfig(bool reset_slideshow, ConfigReload pending = ConfigReload::None) {
    uint8_t* configData = getConfigScratch();
    uint32_t configLen = OD_CONFIG_MAX_SIZE;
    const auto result = od_config_store_load(configData, &configLen);
    if (pending != ConfigReload::None && result == OD_CONFIG_STORE_IO) {
        configReloadAfterPurgeFailure();
        if (pending == ConfigReload::Purge) return s_configLoaded;
    }
    const auto reloadActions = reset_slideshow ? od_action_reload : od_action_reload_retained;
#if OD_CAP_SLIDESHOW
    const bool hadLatch = powerLatchConfigured();
#endif
    wifiConfigured = false;
    wifiSsid[0] = '\0';
    wifiPassword[0] = '\0';
    wifiEncryptionType = 0;

    if (result != OD_CONFIG_STORE_OK) {
        od_config_reset(&globalConfig);
        od_controller_esp_reload();
        od_sd_esp_reload();
        reloadActions(od_hal_uptime_ms());
#if OD_CAP_SLIDESHOW
        if (reset_slideshow && hadLatch) (void)slideshowSaveCursor();
#endif
        return false;
    }

    /* Resets, walks, stores and computes the advisory CRC. globalConfig.loaded is set only on a
     * clean walk; a blob that truncates half-way keeps the packets that preceded the truncation,
     * so `loaded` is what consumers must read, not the counts. */
    const enum od_config_tlv_result walk =
        od_config_parse(&globalConfig, od_span_make(configData, configLen), nullptr);
    od_controller_esp_reload();
    od_sd_esp_reload();
    reloadActions(od_hal_uptime_ms());
#if OD_CAP_SLIDESHOW
    if (reset_slideshow && (hadLatch || powerLatchConfigured())) (void)slideshowSaveCursor();
#endif
    if (walk != OD_CFG_TLV_OK) return false;

    if (globalConfig.led_count > 0) {
        // Re-detect RGB LEDs after a config change.
        activeLedInstance = 0xFF;
    }
    if (globalConfig.wifi_config_loaded) {
        applyWifiConfig(globalConfig.wifi_config);
    }
    return true;
}

bool loadGlobalConfig(bool reset_slideshow) {
    return od_sd_esp_quiesce() && applyStoredConfig(reset_slideshow);
}

static bool s_factoryProvisioned;

void configChangedBySecurityPolicy(void) {
    s_reload = ConfigReload::Policy;
}

void configReloadAfterPurgeFailure(void) {
    // Only a purge preserves the live config. A pending scrub must still drop credentials.
    if (s_reload == ConfigReload::None) s_reload = ConfigReload::Purge;
}

/* SECURITY_V2 7.1 / 10.1, FACTORY_RESET.md 3.1: the reset pin, the boot history, a pending or
 * triggered factory reset, the boot decision and claim-mode entry. After full_config_init()
 * and the RTC wake check (a PCF8563 power-off wake must not count as a power-cycle), before the
 * display and the radio. */
void securityBoot(void) {
    struct od_security_boot_report rep;

    od_security_boot(s_configLoaded ? &securityConfig : nullptr, s_configLoaded,
                     s_factoryProvisioned, &rep);
    od_log_info("sec2: cause=0x%03x k=%u state=%u claim=%u", (unsigned)rep.cause,
                (unsigned)rep.short_boots, (unsigned)rep.state, (unsigned)rep.kind);
    serviceSecurityPolicyReload();
}

void serviceSecurityPolicyReload(void) {
    // A secrets scrub leaves the socket config in use until its open file is closed. A config read
    // sends from the buffer that a reload fills.
    if (s_reload != ConfigReload::None && !od_config_read_active() && !od_sd_esp_transaction_active() &&
        od_sd_esp_quiesce()) {
        const auto pending = s_reload;
        s_reload = ConfigReload::None;
        // The scrub may have dropped every setting, and shutdown needs the panel's.
        if (epdSessionIsWarm()) {
            epdSessionForceOff();
        }
        s_configLoaded = applyStoredConfig(true, pending);
    }
}

void full_config_init() {
    if (!initConfigStorage()) {
        return;
    }

#ifdef FACTORY_CLEAR_CONFIG_ON_BOOT
    od_log_info("Factory clear build: erasing stored config");
    clearStoredConfig();
    od_log_info("Config cleared; skipping load");
    s_configLoaded = false;
    return;
#endif

    bool configLoaded = loadGlobalConfig(false);
    if (!configLoaded && tryProvisionFactoryEmbed()) {
        configLoaded = loadGlobalConfig();
        s_factoryProvisioned = configLoaded;
    }
    if (tryProvisionFactoryPartition()) {
        configLoaded = loadGlobalConfig();
    }
    s_configLoaded = configLoaded;
    if (configLoaded) {
        logWifiRuntimeState();
        encryptionInitialized = true;
        if (globalConfig.loaded && (globalConfig.system_config.device_flags & DEVICE_FLAG_WS_PP_INIT)) {
            od_log_info("Device flag DEVICE_FLAG_WS_PP_INIT is set, calling ws_pp_init()...");
            ws_pp_init();
            od_log_info("ws_pp_init() completed");
        }
        if (globalConfig.loaded && (globalConfig.system_config.device_flags & DEVICE_FLAG_NM420_INIT)) {
            nm420_init();
        }
        sleepHoldBoot();
        if (globalConfig.loaded && globalConfig.display_count > 0 &&
            globalConfig.displays[0].panel_ic_type == OD_PANEL_IC_M5PAPER_960X540) {
            m5paper_init();
        }
        // Must run after config load: latch pins/flag come from globalConfig.
        powerLatchBegin();
    }
}
