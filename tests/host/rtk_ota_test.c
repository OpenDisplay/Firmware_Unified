/* rtk_ota_test.c -- the RTL8752H updater (targets/realtek-bee/src/od_rtk_ota.c) over a simulated
 * flash: an image goes through BEGIN / DATA / FINISH / INSTALL, and every way of getting it
 * wrong ends without an install request. The application bank and the record store are never
 * written: every erase and program is checked against the staging area. */
#include "od_rtk_flash.h"
#include "od_rtk_layout.h"
#include "od_rtk_ota.h"

#include "bearssl_hash.h"

#include <stdio.h>
#include <string.h>

static unsigned g_checks, g_failures;
#define CHECK(c)                                                                \
    do {                                                                        \
        ++g_checks;                                                             \
        if (!(c)) {                                                             \
            ++g_failures;                                                       \
            printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                  \
        }                                                                       \
    } while (0)

/* ---- simulated flash: 0x800000..0x880000 ---- */

static uint8_t g_flash[FLASH_MAX_SIZE];
static unsigned g_stray;        /* erase/program outside the staging area */
static bool g_supply_low;

static uint8_t *at(uint32_t addr)
{
    return &g_flash[addr - FLASH_ADDR];
}

static bool in_stage(uint32_t addr, uint32_t len)
{
    return addr >= OD_RTK_STAGE_BASE && addr + len <= OD_RTK_STAGE_BASE + OD_RTK_STAGE_SIZE;
}

bool od_rtk_flash_writable(uint32_t addr, uint32_t len)
{
    return in_stage(addr, len);
}

bool od_rtk_flash_erase(uint32_t addr)
{
    if (!in_stage(addr, OD_RTK_SECTOR)) {
        g_stray++;
        return false;
    }
    memset(at(addr), 0xFF, OD_RTK_SECTOR);
    return true;
}

bool od_rtk_flash_program(uint32_t addr, const uint8_t *data, uint32_t len)
{
    if (!in_stage(addr, len)) {
        g_stray++;
        return false;
    }
    for (uint32_t i = 0; i < len; ++i) {
        at(addr)[i] &= data[i];
    }
    return true;
}

bool od_rtk_flash_read(uint32_t addr, uint8_t *buf, uint32_t len)
{
    memcpy(buf, at(addr), len);
    return true;
}

bool od_rtk_flash_supply_ok(void)
{
    return !g_supply_low;
}

/* ---- hooks ---- */

static uint8_t g_note[OD_RTK_OTA_REPLY_MAX];
static unsigned g_notes, g_installs;
static uint32_t g_install_len;
static uint8_t g_install_sha[32];
static bool g_needs_unlock, g_session_live = true;

void od_rtk_ota_app_notify(const uint8_t *reply, uint8_t len)
{
    memcpy(g_note, reply, len);
    g_notes++;
}

bool od_rtk_ota_app_needs_unlock(void)
{
    return g_needs_unlock;
}

bool od_rtk_ota_app_unlock_live(void)
{
    return g_session_live;
}

void od_rtk_ota_app_install(uint32_t len, const uint8_t sha[32])
{
    g_installs++;
    g_install_len = len;
    memcpy(g_install_sha, sha, 32);
}

uint8_t od_rtk_ota_app_boot_cause(void)
{
    return 1u;
}

/* ---- images ---- */

#define HDR_IC_TYPE    0x1B2u
#define HDR_CTRL_FLAG  0x1B4u
#define HDR_IMAGE_ID   0x1B6u
#define HDR_UUID       0x1BCu
#define HDR_EXE_BASE   0x1CCu
#define HDR_IMAGE_BASE 0x1D8u

static uint8_t IMG[0x20000];

static void wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static void header(uint8_t *h, uint32_t len)
{
    memset(h, 0xFF, 0x1B0);
    h[HDR_IC_TYPE] = 0x10;
    h[HDR_CTRL_FLAG] = 0x01;
    h[HDR_CTRL_FLAG + 1] = 0x09;
    h[HDR_IMAGE_ID] = 0x93;
    h[HDR_IMAGE_ID + 1] = 0x27;
    for (unsigned i = 0; i < 16; ++i) {
        h[HDR_UUID + i] = (uint8_t)(0x98 + i);
    }
    wr32(&h[HDR_EXE_BASE], OD_RTK_APP_BASE + 0x401u + (len > 0x2000u ? 0x1000u : 0u));
    wr32(&h[HDR_IMAGE_BASE], OD_RTK_APP_BASE);
}

static void make_image(uint32_t len)
{
    for (uint32_t i = 0; i < len; ++i) {
        IMG[i] = (uint8_t)(i * 13u + 5u);
    }
    header(IMG, len);
}

static void reset_all(void)
{
    memset(g_flash, 0xFF, sizeof g_flash);
    header(at(OD_RTK_APP_BASE), 0x10000u);    /* the running image */
    od_rtk_ota_reset();
    od_rtk_ota_link_closed();
    g_notes = g_installs = 0u;
    g_stray = 0u;
    g_supply_low = false;
    g_needs_unlock = false;
    g_session_live = true;
}

static uint8_t cmd(const uint8_t *d, uint16_t n, uint8_t *out)
{
    return od_rtk_ota_write(d, n, out);
}

static void pump(unsigned rounds)
{
    while (rounds-- > 0u) {
        od_rtk_ota_service(0u);
    }
}

static uint8_t begin(uint32_t len, const uint8_t *sha_over, uint32_t sha_len)
{
    uint8_t b[37], out[OD_RTK_OTA_REPLY_MAX];
    br_sha256_context c;

    b[0] = 0x01;
    wr32(&b[1], len);
    br_sha256_init(&c);
    br_sha256_update(&c, sha_over, sha_len);
    br_sha256_out(&c, &b[5]);
    return cmd(b, sizeof b, out) == 0u ? 0u : out[1];
}

static void send_all(uint32_t len)
{
    uint8_t w[5 + 200], out[OD_RTK_OTA_REPLY_MAX];

    for (uint32_t off = 0; off < len; off += 200u) {
        uint32_t n = len - off < 200u ? len - off : 200u;
        w[0] = 0x02;
        wr32(&w[1], off);
        memcpy(&w[5], &IMG[off], n);
        CHECK(cmd(w, (uint16_t)(5u + n), out) == 0u);
    }
}

/* BEGIN through FINISH; returns FINISH's or the verify notification's status. */
static uint8_t stage(uint32_t len)
{
    uint8_t out[OD_RTK_OTA_REPLY_MAX], f = 0x03;

    if (begin(len, IMG, len) != 0u) {
        return 0xEEu;
    }
    pump(64);
    CHECK(g_note[0] == 0x81 && g_note[1] == 0);
    send_all(len);
    if (cmd(&f, 1, out) != 0u) {
        return out[1];
    }
    pump(64);
    CHECK(g_note[0] == 0x83);
    return g_note[1];
}

static void happy_path(void)
{
    uint8_t out[OD_RTK_OTA_REPLY_MAX], i = 0x04;
    const uint32_t len = 0x1C123u;

    reset_all();
    make_image(len);
    CHECK(stage(len) == OD_RTK_OTA_OK);
    CHECK(od_rtk_ota_state() == OD_RTK_OTA_VERIFIED);
    CHECK(memcmp(at(OD_RTK_STAGE_BASE), IMG, len) == 0);
    CHECK(cmd(&i, 1, out) == 6u && out[0] == 0x84 && out[1] == 0);
    od_rtk_ota_service(1000u);    /* arms the delay */
    CHECK(g_installs == 0u);
    od_rtk_ota_service(2000u);
    CHECK(g_installs == 0u);
    od_rtk_ota_service(2600u);
    CHECK(g_installs == 1u && g_install_len == len);
    {
        uint8_t want[32];
        br_sha256_context c;
        br_sha256_init(&c);
        br_sha256_update(&c, IMG, len);
        br_sha256_out(&c, want);
        CHECK(memcmp(g_install_sha, want, 32) == 0);
    }
    /* the header check the boot-time install repeats, on the staged and running headers */
    CHECK(od_rtk_ota_header_ok(at(OD_RTK_STAGE_BASE), at(OD_RTK_APP_BASE), len));
    CHECK(!od_rtk_ota_header_ok(at(OD_RTK_STAGE_BASE), at(OD_RTK_APP_BASE), 0x1000u));
    CHECK(g_stray == 0u);
}

static void failures(void)
{
    uint8_t out[OD_RTK_OTA_REPLY_MAX], i = 0x04, f = 0x03;

    /* too long for the staging area, and too short */
    reset_all();
    CHECK(begin(OD_RTK_IMAGE_MAX + 1u, IMG, 1) == OD_RTK_OTA_E_LENGTH);
    CHECK(begin(OD_RTK_OTA_IMAGE_MIN - 1u, IMG, 1) == OD_RTK_OTA_E_LENGTH);

    /* a hash that does not match */
    reset_all();
    make_image(0x4000u);
    CHECK(begin(0x4000u, IMG, 0x3FFFu) == 0u);
    pump(16);
    send_all(0x4000u);
    CHECK(cmd(&f, 1, out) == 0u);
    pump(16);
    CHECK(g_note[0] == 0x83 && g_note[1] == OD_RTK_OTA_E_HASH);
    CHECK(cmd(&i, 1, out) == 6u && out[1] == OD_RTK_OTA_E_STATE);

    /* headers the running image would not accept */
    for (int k = 0; k < 6; ++k) {
        reset_all();
        make_image(0x4000u);
        switch (k) {
        case 0: IMG[HDR_IC_TYPE] ^= 1; break;
        case 1: IMG[HDR_IMAGE_ID] ^= 1; break;
        case 2: IMG[HDR_UUID + 7] ^= 1; break;
        case 3: IMG[HDR_CTRL_FLAG] |= 2; break;                         /* encrypted */
        case 4: wr32(&IMG[HDR_IMAGE_BASE], 0x857000u); break;
        default: wr32(&IMG[HDR_EXE_BASE], OD_RTK_APP_BASE + 0x8000u); break;  /* past the end */
        }
        CHECK(stage(0x4000u) == OD_RTK_OTA_E_HEADER);
        CHECK(cmd(&i, 1, out) == 6u && out[1] == OD_RTK_OTA_E_STATE);
    }

    /* a gap in the data */
    reset_all();
    make_image(0x4000u);
    CHECK(begin(0x4000u, IMG, 0x4000u) == 0u);
    pump(16);
    {
        uint8_t w[6] = { 0x02, 0x10, 0x00, 0x00, 0x00, 0xAA };
        CHECK(cmd(w, sizeof w, out) == 0u);
    }
    CHECK(cmd(&f, 1, out) == 6u && out[1] == OD_RTK_OTA_E_OFFSET);

    /* the link closes before INSTALL: a verified image stays staged, anything else is dropped */
    reset_all();
    make_image(0x4000u);
    CHECK(begin(0x4000u, IMG, 0x4000u) == 0u);
    pump(16);
    od_rtk_ota_link_closed();
    CHECK(od_rtk_ota_state() == OD_RTK_OTA_IDLE);
    CHECK(stage(0x4000u) == OD_RTK_OTA_OK);
    od_rtk_ota_link_closed();
    CHECK(od_rtk_ota_state() == OD_RTK_OTA_VERIFIED);

    /* a low supply refuses INSTALL and leaves the image verified */
    g_supply_low = true;
    CHECK(cmd(&i, 1, out) == 6u && out[1] == OD_RTK_OTA_E_SUPPLY);
    CHECK(od_rtk_ota_state() == OD_RTK_OTA_VERIFIED);
    CHECK(g_installs == 0u && g_stray == 0u);
}

static void gate(void)
{
    uint8_t out[OD_RTK_OTA_REPLY_MAX], s5 = 0x05, i = 0x04;

    reset_all();
    g_needs_unlock = true;
    make_image(0x4000u);
    CHECK(begin(0x4000u, IMG, 0x4000u) == OD_RTK_OTA_E_LOCKED);
    CHECK(cmd(&s5, 1, out) == 13u && out[0] == 0x85);              /* STATUS always answers */
    od_rtk_ota_unlock();
    CHECK(stage(0x4000u) == OD_RTK_OTA_OK);
    g_session_live = false;                                         /* the session ended */
    CHECK(cmd(&i, 1, out) == 6u && out[1] == OD_RTK_OTA_E_LOCKED);
    g_session_live = true;
    CHECK(cmd(&i, 1, out) == 6u && out[1] == OD_RTK_OTA_E_LOCKED); /* needs a new ENTER_DFU */
    od_rtk_ota_unlock();
    CHECK(cmd(&i, 1, out) == 6u && out[1] == OD_RTK_OTA_OK);
    od_rtk_ota_service(0u);
    od_rtk_ota_service(2000u);
    CHECK(g_installs == 1u);
}

int main(void)
{
    happy_path();
    failures();
    gate();
    printf("rtk_ota: %u checks, %u failures\n", g_checks, g_failures);
    return g_failures == 0u ? 0 : 1;
}
