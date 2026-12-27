/* The WiFi station and LAN listener of targets/esp32-idf/src/wifi_service.cpp across live config
 * writes, new display keys and weak signals, over a model of the ESP-IDF station. The model keeps
 * the rules that matter here: a joining station refuses a configuration, a scan and a second
 * connect, a connected one ignores a second connect and still returns ESP_OK, esp_wifi_disconnect()
 * runs the disconnect handler before it returns, and an armed RSSI threshold reports once, also a
 * signal that was below it already. */
#include "od_check.h"

#include "od_cmd.h"
#include "od_config.h"
#include "od_sec2.h"
#include "esp_attr.h"
#include "esp_err.h"
#include "esp_heap_caps.h"

#include <arpa/inet.h>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <initializer_list>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/ioctl.h>
#include <sys/socket.h>

// ------------------------------------------------------------------------------- station ---
#define ESP_ERR_WIFI_NOT_STARTED 0x3002
#define ESP_ERR_WIFI_STATE 0x3006
#define ESP_ERR_WIFI_CONN 0x3007
#define WIFI_INIT_CONFIG_DEFAULT() {}
#define IPSTR "%d.%d.%d.%d"
#define IP2STR(ip) 192, 0, 2, (int)(ip)->addr

typedef const char *esp_event_base_t;
typedef void (*esp_event_handler_t)(void *, esp_event_base_t, int32_t, void *);
enum { ESP_EVENT_ANY_ID = -1 };
enum { WIFI_EVENT_SCAN_DONE = 1, WIFI_EVENT_STA_CONNECTED = 4, WIFI_EVENT_STA_DISCONNECTED, WIFI_EVENT_STA_BSS_RSSI_LOW = 16 };
enum { IP_EVENT_STA_GOT_IP };
enum { WIFI_STORAGE_RAM, WIFI_MODE_STA, WIFI_IF_STA };
enum { WIFI_FAST_SCAN, WIFI_ALL_CHANNEL_SCAN };
enum { WIFI_CONNECT_AP_BY_SIGNAL };
struct esp_netif_t;
struct esp_ip4_addr_t { uint32_t addr; };
struct esp_netif_ip_info_t { esp_ip4_addr_t ip; };
struct ip_event_got_ip_t { esp_netif_ip_info_t ip_info; };
struct wifi_init_config_t {};
struct wifi_event_sta_connected_t { uint8_t channel; };
struct wifi_event_sta_disconnected_t { uint8_t reason; };
struct wifi_event_bss_rssi_low_t { int32_t rssi; };
struct wifi_ap_record_t { uint8_t bssid[6]; uint8_t ssid[33]; uint8_t primary; int8_t rssi; };
struct wifi_scan_config_t { uint8_t *ssid; bool show_hidden, coex_background_scan; uint8_t home_chan_dwell_time; };
struct wifi_config_t {
    struct {
        uint8_t ssid[32], password[64];
        int scan_method, sort_method;
        bool bssid_set;
        uint8_t bssid[6], channel;
    } sta;
};

static esp_event_base_t WIFI_EVENT = "wifi", IP_EVENT = "ip";
static esp_event_handler_t on_wifi, on_rssi, on_ip;
static enum { STOPPED, IDLE, JOINING, JOINED } station;
static wifi_config_t network;

static esp_err_t esp_netif_init() { return ESP_OK; }
static esp_err_t esp_event_loop_create_default() { return ESP_OK; }
static esp_netif_t *esp_netif_create_default_wifi_sta() { return nullptr; }
static esp_err_t esp_netif_get_ip_info(esp_netif_t *, esp_netif_ip_info_t *) { return ESP_FAIL; }
[[maybe_unused]] static bool esp_netif_is_netif_up(esp_netif_t *) { return station == JOINED; }
static esp_err_t esp_event_handler_register(esp_event_base_t base, int32_t id, esp_event_handler_t fn, void *)
{
    (base == IP_EVENT ? on_ip : id == ESP_EVENT_ANY_ID ? on_wifi : on_rssi) = fn;
    return ESP_OK;
}
static esp_err_t esp_wifi_init(const wifi_init_config_t *) { return ESP_OK; }
static esp_err_t esp_wifi_set_storage(int) { return ESP_OK; }
static esp_err_t esp_wifi_set_mode(int) { return ESP_OK; }
static esp_err_t esp_wifi_set_max_tx_power(int8_t) { return ESP_OK; }

/* What the radio hears. The station is on the first access point until a join finds another. */
static wifi_ap_record_t air[3];
static size_t air_n, own_ap, heard;
static int limit_dbm;        // 0 = not armed
static bool scanning;
static enum { NOBODY, EARLY, LATE } visitor;   // connects during the next scan; LATE = right before its end
static unsigned looks;
static uint64_t rtc_us;
[[maybe_unused]] static uint64_t esp_rtc_get_time_us() { return rtc_us; }
static esp_err_t esp_wifi_set_rssi_threshold(int32_t dbm)
{
    CHECK(dbm >= -100 && dbm <= 10);
    limit_dbm = dbm;
    return ESP_OK;
}
[[maybe_unused]] static esp_err_t esp_wifi_scan_start(const wifi_scan_config_t *scan, bool block)
{
    if (station != JOINED) return ESP_ERR_WIFI_STATE;
    CHECK(!block && strcmp((const char *)scan->ssid, (const char *)network.sta.ssid) == 0);
    CHECK(scan->home_chan_dwell_time >= 30u);
    scanning = true;
    ++looks;
    return ESP_OK;
}
[[maybe_unused]] static esp_err_t esp_wifi_scan_get_ap_record(wifi_ap_record_t *ap)
{
    if (heard == air_n) return ESP_FAIL;
    *ap = air[heard++];
    return ESP_OK;
}
static esp_err_t esp_wifi_get_config(int, wifi_config_t *out) { *out = network; return ESP_OK; }
static esp_err_t esp_wifi_set_config(int, const wifi_config_t *in)
{
    if (station == JOINING) return ESP_ERR_WIFI_STATE;
    network = *in;
    return ESP_OK;
}
static esp_err_t esp_wifi_start() { if (station == STOPPED) station = IDLE; return ESP_OK; }
static esp_err_t esp_wifi_stop() { station = STOPPED; return ESP_OK; }
static esp_err_t esp_wifi_connect()
{
    if (station == STOPPED) return ESP_ERR_WIFI_NOT_STARTED;
    if (station == JOINING) return ESP_ERR_WIFI_CONN;
    if (station == IDLE) station = JOINING;   // when joined, it only logs a warning
    return ESP_OK;
}
static void drop()
{
    wifi_event_sta_disconnected_t e = { 36u };
    station = IDLE;
    on_wifi(nullptr, WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, &e);
}
static esp_err_t esp_wifi_disconnect() { if (station > IDLE) drop(); return ESP_OK; }
static esp_err_t esp_wifi_sta_get_ap_info(wifi_ap_record_t *ap)
{
    *ap = air[own_ap];
    return station == JOINED ? ESP_OK : ESP_FAIL;
}

// ------------------------------------------------------------------------ mDNS and sockets ---
struct mdns_txt_item_t { const char *key, *value; };
static bool mdns_up;
static esp_err_t mdns_init() { mdns_up = true; return ESP_OK; }
static void mdns_free() { mdns_up = false; }
static esp_err_t mdns_hostname_set(const char *) { return ESP_OK; }
static esp_err_t mdns_instance_name_set(const char *) { return ESP_OK; }
static esp_err_t mdns_service_remove_all() { return ESP_OK; }
static esp_err_t mdns_service_txt_item_set(const char *, const char *, const char *, const char *) { return ESP_OK; }
static esp_err_t mdns_service_add(const char *, const char *, const char *, uint16_t, mdns_txt_item_t *, size_t) { return ESP_OK; }

enum { LISTENER = 10, CLIENT = 11 };
static bool listening, client, client_waits;
static uint8_t inbox[64];
static size_t inbox_n;
static int lwip_socket(int, int, int) { return LISTENER; }
static int lwip_bind(int, const sockaddr *, socklen_t) { return 0; }
static int lwip_listen(int, int) { listening = true; return 0; }
static int lwip_fcntl(int, int, int) { return 0; }
static int lwip_setsockopt(int, int, int, const void *, socklen_t) { return 0; }
static int lwip_getpeername(int, sockaddr *, socklen_t *) { return -1; }
static int lwip_accept(int, sockaddr *, socklen_t *)
{
    if (!client_waits) return -1;
    client_waits = false;
    client = true;
    return CLIENT;
}
static int lwip_close(int fd) { (fd == LISTENER ? listening : client) = false; return 0; }
static int lwip_send(int, const void *, size_t n, int) { return (int)n; }
static int lwip_ioctl(int, long, int *n) { *n = (int)inbox_n; return 0; }
static int lwip_recv(int, void *out, size_t n, int flags)
{
    if (flags & MSG_PEEK) { errno = EWOULDBLOCK; return -1; }
    memcpy(out, inbox, n);
    inbox_n = 0;
    return (int)n;
}

// ------------------------------ TLS: a configuration takes one PSK, the first, until it is freed ---
#define MBEDTLS_TLS_ECDHE_PSK_WITH_AES_128_CBC_SHA256 1
enum { MBEDTLS_ERR_NET_CONN_RESET = -80, MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY = -4, MBEDTLS_ERR_SSL_WANT_READ, MBEDTLS_ERR_SSL_WANT_WRITE };
enum { MBEDTLS_ERR_SSL_FEATURE_UNAVAILABLE = -0x7080, MBEDTLS_ERR_SSL_INVALID_MAC = -0x7180, MBEDTLS_ERR_SSL_ALLOC_FAILED = -0x7F00 };
enum { MBEDTLS_SSL_IS_SERVER, MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT };
struct mbedtls_ssl_config { uint8_t psk[16]; size_t psk_n; };
struct mbedtls_ssl_context { const mbedtls_ssl_config *conf; };
struct mbedtls_ctr_drbg_context {};
struct mbedtls_entropy_context { bool memory; };   // held from the first seed until it is freed
template <class... A> static int tls(A...) { return 0; }
static enum { NOTHING, SEED, DEFAULTS, PSK } fails;
static int fail(int step) { return fails == step ? MBEDTLS_ERR_SSL_ALLOC_FAILED : 0; }
static uint8_t display_key, client_key;   // one digit stands for a key, 0 for none
/* The digit is a key's last byte and the rest is 0, so two keys look the same until their end. */
static void key_bytes(uint8_t *out, uint8_t key) { memset(out, 0, 16u); out[15] = key; }
static void mbedtls_ssl_config_init(mbedtls_ssl_config *c) { *c = {}; }
static void mbedtls_ssl_config_free(mbedtls_ssl_config *c) { *c = {}; }
static int mbedtls_ssl_conf_psk(mbedtls_ssl_config *c, const unsigned char *psk, size_t n, const unsigned char *, size_t)
{
    if (c->psk_n != 0u) return MBEDTLS_ERR_SSL_FEATURE_UNAVAILABLE;
    if (fails == PSK) return fail(PSK);
    c->psk_n = n;
    memcpy(c->psk, psk, n);
    return 0;
}
/* A session takes two buffers, the content and 333 bytes each, through the allocator it was given. */
#define MBEDTLS_SSL_IN_CONTENT_LEN 16384
#define MBEDTLS_SSL_OUT_CONTENT_LEN 4096
static void *(*tls_calloc)(size_t, size_t) = calloc;
static void (*tls_free)(void *) = free;
static void *tls_in, *tls_out;
static int mbedtls_platform_set_calloc_free(void *(*c)(size_t, size_t), void (*f)(void *)) { tls_calloc = c; tls_free = f; return 0; }
static int mbedtls_ssl_setup(mbedtls_ssl_context *s, const mbedtls_ssl_config *c)
{
    s->conf = c;
    tls_in = tls_calloc(1, MBEDTLS_SSL_IN_CONTENT_LEN + 333u);
    tls_out = tls_calloc(1, MBEDTLS_SSL_OUT_CONTENT_LEN + 333u);
    return 0;
}
static void mbedtls_ssl_free(mbedtls_ssl_context *) { tls_free(tls_in); tls_free(tls_out); tls_in = tls_out = nullptr; }
static int mbedtls_ssl_handshake(mbedtls_ssl_context *s)
{
    uint8_t key[16];
    key_bytes(key, client_key);
    return s->conf->psk_n == 16u && memcmp(s->conf->psk, key, 16u) == 0 ? 0 : MBEDTLS_ERR_SSL_INVALID_MAC;
}
static int mbedtls_ssl_read(mbedtls_ssl_context *, unsigned char *, size_t) { return MBEDTLS_ERR_SSL_WANT_READ; }
static int mbedtls_ctr_drbg_random(void *, unsigned char *, size_t) { return 0; }
static int mbedtls_entropy_func(void *, unsigned char *, size_t) { return 0; }
static void mbedtls_entropy_init(mbedtls_entropy_context *e) { *e = {}; }
static void mbedtls_entropy_free(mbedtls_entropy_context *e) { *e = {}; }
template <class F> static int mbedtls_ctr_drbg_seed(mbedtls_ctr_drbg_context *, F, mbedtls_entropy_context *e, const unsigned char *, size_t)
{
    e->memory = true;
    return fail(SEED);
}
static int mbedtls_ssl_config_defaults(mbedtls_ssl_config *, int, int, int) { return fail(DEFAULTS); }
#define mbedtls_ctr_drbg_free tls
#define mbedtls_ctr_drbg_init tls
#define mbedtls_ssl_close_notify tls
#define mbedtls_ssl_conf_ciphersuites tls
#define mbedtls_ssl_conf_rng tls
#define mbedtls_ssl_init tls
#define mbedtls_ssl_set_bio tls
#define mbedtls_ssl_write tls

static size_t reserved, late;   // internal memory taken in advance, and while a client is there
static void *heap_caps_calloc(size_t n, size_t size, uint32_t) { late += n * size; return calloc(n, size); }

#include "wifi_service.cpp"

// ------------------------------------------------------------------------- the rest of it ---
struct od_config globalConfig;
char wifiSsid[33], wifiPassword[33];
uint8_t wifiEncryptionType, msd_payload[16];
bool wifiConfigured, wifiConnected, wifiInitialized, wifiServerConnected;
uint16_t wifiServerPort;
uint8_t *tcpReceiveBuffer;
uint32_t tcpReceiveBufferPos;
BleTransport ble;
static LinkId owner;
static unsigned cleanups;

const char *BleTransport::addressString() { return ""; }
void *heap_caps_malloc(size_t n, uint32_t) { reserved += n; return malloc(n); }
void heap_caps_free(void *p) { free(p); }
size_t heap_caps_get_free_size(uint32_t) { return 0u; }
size_t heap_caps_get_largest_free_block(uint32_t) { return 0u; }
const char *esp_err_to_name(esp_err_t) { return ""; }
bool od_claim_mode_active(void) { return false; }
enum od_sec2_state od_sec2_state(void) { return display_key != 0u ? OD_SEC2_CLAIMED : OD_SEC2_UNCLAIMED; }
bool od_sec2_k_lan(uint8_t *out) { key_bytes(out, display_key); return display_key != 0u; }
void od_hal_delay_ms(uint32_t) {}
uint32_t od_hal_uptime_ms(void) { return 0u; }
bool transferActive(void) { return false; }
void getChipIdHex(char *out, size_t) { out[0] = '\0'; }
void getAuthDeviceIdBytes(uint8_t *out) { memset(out, 0, 4u); }
uint8_t getFirmwareMajor() { return 3u; }
uint8_t getFirmwareMinor() { return 0u; }
LinkId linkOwnerId(void) { return owner; }
uint16_t linkNextEpoch(void) { return 1u; }
bool linkClaim(LinkId id) { owner = id; return true; }
void linkStampOwnerCommand(void) {}
void requestTransferSessionCleanup(void) { ++cleanups; owner = {}; }

static void config_write(const char *ssid)
{
    wifiConfigured = ssid != nullptr;
    snprintf(wifiSsid, sizeof wifiSsid, "%s", ssid != nullptr ? ssid : "");
    initWiFi(false);
}

/* One command: a config write that arrives over the LAN connection. */
static const char *lan_write;
od_frame_outcome_t od_dispatch_app_frame(const od_reply_t *, uint8_t *, uint16_t)
{
    config_write(lan_write);
    return OD_FRAME_ACCEPTED;
}
static void lan_config_write(const char *ssid)
{
    static const uint8_t frame[] = { 2u, 0u, 0u, 0x41u };
    lan_write = ssid;
    memcpy(inbox, frame, sizeof frame);
    inbox_n = sizeof frame;
    handleWiFiServer();
}

/* The access points in reach, for one that the display is on the first. */
static void hears(int first, int second = 0, const char *ssid = "one", int third = 0)
{
    air_n = own_ap = 0u;
    heard = 0u;
    for (const int dbm : { first, second, third }) {
        if (dbm == 0) continue;
        air[air_n] = { { 2, 0, 0, 0, 0, (uint8_t)(1u + air_n) }, {}, 6, (int8_t)dbm };
        snprintf((char *)air[air_n].ssid, sizeof air[air_n].ssid, "%s", air_n == 1u ? ssid : "one");
        ++air_n;
    }
}

static bool runs(const char *ssid) { return strcmp((const char *)network.sta.ssid, ssid) == 0; }
static void passes(void) { for (int i = 0; i < 3; ++i) handleWiFiServer(); }

/* This long with nobody connected. The driver reports a low signal within half a minute, and a scan
 * takes less. */
static void hours(double h)
{
    for (unsigned i = 0; i < (unsigned)(h * 120.0 + 0.5) && station == JOINED; ++i) {
        rtc_us += 30000000u;
        if (limit_dbm != 0 && air[own_ap].rssi < limit_dbm) {
            wifi_event_bss_rssi_low_t e = { air[own_ap].rssi };
            limit_dbm = 0;
            on_rssi(nullptr, WIFI_EVENT, WIFI_EVENT_STA_BSS_RSSI_LOW, &e);
        }
        handleWiFiServer();
        if (scanning) {
            client_waits = visitor != NOBODY;
            if (visitor == EARLY) handleWiFiServer();
            visitor = NOBODY;
            scanning = false;
            heard = 0u;
            on_wifi(nullptr, WIFI_EVENT, WIFI_EVENT_SCAN_DONE, nullptr);
        }
        handleWiFiServer();
    }
}

/* The access point answers, and a LAN client connects. */
static void join(void)
{
    ip_event_got_ip_t ip = {};
    station = JOINED;
    on_ip(nullptr, IP_EVENT, IP_EVENT_STA_GOT_IP, &ip);
    client_waits = true;
    passes();
    CHECK(listening && mdns_up && client && owner.who == OWNER_LAN);
}

/* A client with this key connects, after the last one has left. */
static bool lets_in(uint8_t key)
{
    disconnectWiFiServer();
    client_key = key;
    client_waits = true;
    passes();
    return lanTlsSessionEstablished();
}

static void start(const char *ssid)
{
    config_write(nullptr);
    passes();
    cleanups = 0u;
    config_write(ssid);
    CHECK(station == JOINING && runs(ssid) && !listening && !client);
}

/* A wake from deep sleep: a fresh boot that still knows the access point. */
static void wake(void)
{
    station = STOPPED;
    network = {};
    wifiInitialized = wifiConnected = wifiServerConnected = false;
    listening = client = s_mdnsUp = false;
    s_lanListenFd = s_lanClientFd = -1;
    owner = {};
    initWiFi(false);
    CHECK(station == JOINING && network.sta.bssid_set);
}

/* On the first of these access points, with nobody connected. */
static void on_weak_link(void)
{
    start("one");
    join();
    disconnectWiFiServer();
    looks = 0u;
}

int main(void)
{
    odLanReserveRxBuffer();
    hears(-50);
    globalConfig.system_config.communication_modes = COMM_MODE_WIFI;

    CASE("a new network replaces the one the station is trying to join");
    start("one");
    config_write("two");
    CHECK(station == JOINING && runs("two"));

    CASE("a new network replaces a live link, whose LAN session ends");
    start("one");
    join();
    config_write("two");
    passes();
    CHECK(station == JOINING && runs("two") && !network.sta.bssid_set && !client && cleanups == 1u);
    join();

    CASE("a write that leaves the network alone keeps the link and the LAN session");
    start("one");
    join();
    lan_config_write("one");
    passes();
    CHECK(station == JOINED && listening && client && cleanups == 0u);

    CASE("WiFi off stops the station and the LAN server, and it stays off");
    start("one");
    join();
    globalConfig.system_config.communication_modes = 0u;
    initWiFi(false);
    passes();
    CHECK(station == STOPPED && !listening && !mdns_up && !client && cleanups == 1u);
    globalConfig.system_config.communication_modes = COMM_MODE_WIFI;
    initWiFi(false);
    CHECK(station == JOINING);
    join();

    CASE("the write that removes the network may arrive over it");
    start("one");
    join();
    lan_config_write(nullptr);
    passes();
    CHECK(station == STOPPED && !listening && !client && cleanups == 1u && tcpReceiveBufferPos == 0u);

    CASE("off holds for a station that joined through the cached access point");
    start("one");
    join();
    wake();
    join();
    config_write(nullptr);
    passes();
    CHECK(station == STOPPED);

    CASE("an unreachable cached access point falls back to a scan");
    start("one");
    join();
    wake();
    drop();
    passes();
    CHECK(station == JOINING && !network.sta.bssid_set);

    CASE("a roam leaves the cached access point");
    hears(-78, -60);
    start("one");
    join();
    wake();
    join();
    disconnectWiFiServer();
    hours(0.1);
    CHECK(station == JOINING && !network.sta.bssid_set);

    CASE("a weak signal without a better access point keeps the link, and is looked at once an hour");
    for (const int other : { 0, -71 }) {
        hears(-78, other);
        on_weak_link();
        hours(0.9);
        CHECK(station == JOINED && listening && looks == 1u);
        hours(23.0);
        CHECK(station == JOINED && listening && looks == 24u);
    }

    CASE("a good signal starts no look");
    hears(-74, -40);
    on_weak_link();
    hours(24.0);
    CHECK(station == JOINED && looks == 0u);

    CASE("a network of another name is no better access point");
    hears(-78, -40, "two");
    on_weak_link();
    hours(2.0);
    CHECK(station == JOINED);

    CASE("the display moves to an access point that is 8 dB stronger");
    hears(-78, -90, "one", -70);
    on_weak_link();
    hours(0.1);
    CHECK(station == JOINING && !network.sta.bssid_set && looks == 1u);

    CASE("back on the weak one, because the strong one refused, it stays for an hour");
    join();
    disconnectWiFiServer();
    hours(0.9);
    CHECK(station == JOINED && looks == 1u);
    hours(0.2);
    CHECK(station == JOINING && looks == 2u);

    CASE("a signal that has got much weaker is looked at before the hour is over");
    hears(-78);
    on_weak_link();
    hours(0.1);
    CHECK(looks == 1u);
    hears(-85, -60);
    hours(0.2);
    CHECK(station == JOINED && looks == 1u);
    hears(-86, -60);
    hours(0.1);
    CHECK(station == JOINING && looks == 2u);

    CASE("a signal below the lowest threshold is looked at once an hour too");
    hears(-101);
    on_weak_link();
    hours(0.9);
    CHECK(station == JOINED && looks == 1u);
    hours(23.0);
    CHECK(station == JOINED && looks == 24u);

    CASE("the hour goes on in deep sleep");
    hears(-78);
    on_weak_link();
    hours(0.1);
    for (unsigned i = 0u; i < 4u; ++i) {
        rtc_us += 600000000u;
        wake();
        join();
        disconnectWiFiServer();
        hours(0.02);
    }
    CHECK(station == JOINED && looks == 1u);
    rtc_us += 1200000000u;
    wake();
    join();
    disconnectWiFiServer();
    hours(0.02);
    CHECK(station == JOINED && looks == 2u);

    CASE("a connected client is not disturbed by a look");
    hears(-78, -60);
    start("one");
    join();
    looks = 0u;
    hours(2.0);
    CHECK(station == JOINED && client && looks == 0u);
    disconnectWiFiServer();
    hours(0.1);
    CHECK(station == JOINING && looks == 1u);

    CASE("a signal that recovered while a client was connected is looked at when it gets weak again");
    static const int recovers[][3] = { { -78, -60, -80 }, { -90, -78, -88 } };   // reported, after it, later
    for (const auto &dbm : recovers) {
        hears(dbm[0]);
        start("one");
        join();
        looks = 0u;
        hours(1.0);
        hears(dbm[1]);
        disconnectWiFiServer();
        hours(0.1);
        CHECK(station == JOINED && looks == 1u);
        hears(dbm[2], -60);
        hours(0.1);
        CHECK(station == JOINING && looks == 2u);
    }

    CASE("after a client that connected during a look, the display looks again before it moves");
    for (const auto when : { EARLY, LATE }) {
        for (const int later : { -60, -78 }) {
            hears(-78, -60);
            on_weak_link();
            visitor = when;
            hours(5.0);
            CHECK(station == JOINED && client && looks == 1u);
            hears(later, -60);
            disconnectWiFiServer();
            hours(0.1);
            CHECK(looks == 2u && station == (later == -60 ? JOINED : JOINING));
        }
    }

    CASE("a client that waits when a look is due is served first");
    hears(-78, -60);
    on_weak_link();
    client_waits = true;
    hours(2.0);
    CHECK(station == JOINED && client && looks == 0u);
    disconnectWiFiServer();
    hours(0.1);
    CHECK(station == JOINING && looks == 1u);
    hears(-50);

    CASE("only a claimed display that uses Wi-Fi takes memory for encrypted connections in advance");
    start("one");
    od_tls_reserve_records();
    CHECK(reserved == 0u);
    display_key = 1u;
    config_write(nullptr);
    od_tls_reserve_records();
    CHECK(reserved == 0u);
    config_write("one");
    globalConfig.system_config.communication_modes = 0u;
    od_tls_reserve_records();
    CHECK(reserved == 0u);
    globalConfig.system_config.communication_modes = COMM_MODE_WIFI;
    od_tls_reserve_records();
    CHECK(reserved != 0u);

    CASE("a new display key replaces the old one on the network at once");
    start("one");
    station = JOINED;
    passes();
    CHECK(lets_in(1u) && !lets_in(2u));
    display_key = 2u;                         // replaced over Bluetooth
    CHECK(!lets_in(1u));
    CHECK(lets_in(2u));

    CASE("a display without a key takes none, and the next owner's is the only one");
    display_key = 0u;
    CHECK(!lets_in(1u) && !lets_in(2u));
    display_key = 3u;
    CHECK(!lets_in(1u) && !lets_in(2u));
    CHECK(lets_in(3u));

    CASE("the buffers of a client come from the memory taken in advance, which is not much larger");
    late = 0u;
    CHECK(lets_in(3u) && late == 0u);
    CHECK(reserved < 23u * 1024u);

    CASE("a TLS setup that fails gives its memory back, and the next one works");
    for (int step = SEED; step <= PSK; ++step) {
        display_key = (uint8_t)(3 + step);
        fails = (decltype(fails))step;
        CHECK(!lets_in(display_key) && !tlsEntropy.memory);
        fails = NOTHING;
        CHECK(lets_in(display_key));
    }

    return OD_CHECK_REPORT("esp32_wifi");
}
