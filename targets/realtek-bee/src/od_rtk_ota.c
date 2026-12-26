/* The updater state machine (od_rtk_ota.h). */
#include "od_rtk_ota.h"

#include "od_rtk_flash.h"
#include "od_rtk_layout.h"

#include "bearssl_hash.h"

#include <string.h>

/* Delay between acknowledging INSTALL and starting it, so the notification leaves the radio. */
#define INSTALL_DELAY_MS 1500u
#define VERIFY_STEP      0x1000u

/* The vendor image header at the start of the bank (T_IMG_HEADER_FORMAT, patch_header_check.h):
 * a 432-byte authentication block, then the control header and what follows it. */
#define HDR_IC_TYPE      0x1B2u
#define HDR_CTRL_FLAG    0x1B4u   /* u16: bit 0 executed in place, bit 1 encrypted */
#define HDR_IMAGE_ID     0x1B6u   /* u16 */
#define HDR_UUID         0x1BCu   /* 16 bytes: the ROM symbol table the image was built against */
#define HDR_EXE_BASE     0x1CCu   /* u32: the entry point */
#define HDR_IMAGE_BASE   0x1D8u   /* u32 */
#define FLAG_XIP         0x0001u
#define FLAG_ENC         0x0002u

static struct {
    enum od_rtk_ota_state state;
    enum od_rtk_ota_err   err;
    uint32_t len;
    uint32_t next;        /* ERASING: next sector offset; RECEIVING, VERIFYING: next byte */
    uint8_t  sha[32];     /* what the host said the image hashes to */
    bool     install_due;
    uint32_t install_at;
} s;

static br_sha256_context s_hash;
static bool s_unlocked;

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint16_t rd16(const uint8_t *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}

static void wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static uint8_t reply(uint8_t out[OD_RTK_OTA_REPLY_MAX], uint8_t op, uint8_t status, uint32_t arg)
{
    out[0] = (uint8_t)(op | 0x80u);
    out[1] = status;
    wr32(&out[2], arg);
    return 6u;
}

static void notify(uint8_t op, enum od_rtk_ota_err e, uint32_t arg)
{
    uint8_t out[OD_RTK_OTA_REPLY_MAX];

    od_rtk_ota_app_notify(out, reply(out, op, (uint8_t)e, arg));
}

static void fail(enum od_rtk_ota_err e)
{
    s.state = OD_RTK_OTA_FAILED;
    s.err = e;
}

void od_rtk_ota_reset(void)
{
    memset(&s, 0, sizeof s);
}

enum od_rtk_ota_state od_rtk_ota_state(void)
{
    return s.state;
}

bool od_rtk_ota_busy(void)
{
    return s.state == OD_RTK_OTA_ERASING || s.state == OD_RTK_OTA_VERIFYING ||
           s.state == OD_RTK_OTA_INSTALLING;
}

void od_rtk_ota_unlock(void)
{
    s_unlocked = true;
}

void od_rtk_ota_link_closed(void)
{
    s_unlocked = false;
    if (s.state != OD_RTK_OTA_VERIFIED && s.state != OD_RTK_OTA_INSTALLING) {
        od_rtk_ota_reset();
    }
}

static uint8_t on_begin(const uint8_t *d, uint16_t n, uint8_t *out)
{
    uint32_t len;

    if (n != 37u) {
        return reply(out, 0x01u, OD_RTK_OTA_E_LENGTH, 0u);
    }
    if (s.state == OD_RTK_OTA_INSTALLING) {
        return reply(out, 0x01u, OD_RTK_OTA_E_STATE, 0u);
    }
    len = rd32(&d[1]);
    od_rtk_ota_reset();
    if (len < OD_RTK_OTA_IMAGE_MIN || len > OD_RTK_IMAGE_MAX) {
        return reply(out, 0x01u, OD_RTK_OTA_E_LENGTH, len);
    }
    if (!od_rtk_flash_supply_ok()) {
        return reply(out, 0x01u, OD_RTK_OTA_E_SUPPLY, len);
    }
    memcpy(s.sha, &d[5], sizeof s.sha);
    s.state = OD_RTK_OTA_ERASING;
    s.len = len;
    s.next = 0u;
    return 0u; /* the reply follows when the erase completes */
}

static uint8_t on_data(const uint8_t *d, uint16_t n)
{
    uint32_t off, cnt;

    if (s.state != OD_RTK_OTA_RECEIVING) {
        if (s.state != OD_RTK_OTA_FAILED) {
            fail(OD_RTK_OTA_E_STATE);
        }
        return 0u;
    }
    if (n < 6u) {
        fail(OD_RTK_OTA_E_LENGTH);
        return 0u;
    }
    off = rd32(&d[1]);
    cnt = (uint32_t)(n - 5u);
    if (off != s.next || cnt > s.len - s.next) {
        fail(OD_RTK_OTA_E_OFFSET);
        return 0u;
    }
    if (!od_rtk_flash_supply_ok()) {
        fail(OD_RTK_OTA_E_SUPPLY);
        return 0u;
    }
    if (!od_rtk_flash_program(OD_RTK_STAGE_BASE + off, &d[5], cnt)) {
        fail(OD_RTK_OTA_E_FLASH);
        return 0u;
    }
    s.next += cnt;
    return 0u;
}

bool od_rtk_ota_header_ok(const uint8_t *st, const uint8_t *run, uint32_t len)
{
    const uint32_t flag = rd16(&st[HDR_CTRL_FLAG]);
    const uint32_t exe = rd32(&st[HDR_EXE_BASE]);

    return st[HDR_IC_TYPE] == run[HDR_IC_TYPE] &&
           rd16(&st[HDR_IMAGE_ID]) == rd16(&run[HDR_IMAGE_ID]) &&
           (flag & FLAG_XIP) != 0u && (flag & FLAG_ENC) == 0u &&
           memcmp(&st[HDR_UUID], &run[HDR_UUID], 16u) == 0 &&
           rd32(&st[HDR_IMAGE_BASE]) == OD_RTK_APP_BASE &&
           (exe & 1u) != 0u && exe >= OD_RTK_APP_BASE + 0x400u && exe < OD_RTK_APP_BASE + len;
}

/* The staged header against the running one. */
static bool header_ok(void)
{
    uint8_t st[OD_RTK_OTA_HDR_LEN], run[OD_RTK_OTA_HDR_LEN];

    return od_rtk_flash_read(OD_RTK_STAGE_BASE, st, sizeof st) &&
           od_rtk_flash_read(OD_RTK_APP_BASE, run, sizeof run) &&
           od_rtk_ota_header_ok(st, run, s.len);
}

static uint8_t on_finish(uint16_t n, uint8_t *out)
{
    if (n != 1u) {
        return reply(out, 0x03u, OD_RTK_OTA_E_LENGTH, 0u);
    }
    if (s.state == OD_RTK_OTA_FAILED) {
        return reply(out, 0x03u, (uint8_t)s.err, s.next);
    }
    if (s.state != OD_RTK_OTA_RECEIVING) {
        return reply(out, 0x03u, OD_RTK_OTA_E_STATE, 0u);
    }
    if (s.next != s.len) {
        fail(OD_RTK_OTA_E_OFFSET);
        return reply(out, 0x03u, OD_RTK_OTA_E_OFFSET, s.next);
    }
    if (!header_ok()) {
        fail(OD_RTK_OTA_E_HEADER);
        return reply(out, 0x03u, OD_RTK_OTA_E_HEADER, 0u);
    }
    s.state = OD_RTK_OTA_VERIFYING;
    s.next = 0u;
    br_sha256_init(&s_hash);
    return 0u; /* the reply follows when the hash pass completes */
}

uint8_t od_rtk_ota_write(const uint8_t *data, uint16_t len, uint8_t out[OD_RTK_OTA_REPLY_MAX])
{
    if (data == NULL || len == 0u) {
        return 0u;
    }
    if (data[0] != 0x05u && od_rtk_ota_app_needs_unlock()) {
        /* BEGIN and INSTALL, the two ops that change what the tag runs, also need the session
         * that unlocked to be live. DATA and FINISH do not, so an upload may outlast it. */
        if (s_unlocked && (data[0] == 0x01u || data[0] == 0x04u) && !od_rtk_ota_app_unlock_live()) {
            s_unlocked = false;
        }
        if (!s_unlocked) {
            return reply(out, data[0] & 0x7Fu, OD_RTK_OTA_E_LOCKED, 0u);
        }
    }
    switch (data[0]) {
    case 0x01u:
        return on_begin(data, len, out);
    case 0x02u:
        return on_data(data, len);
    case 0x03u:
        return on_finish(len, out);
    case 0x04u:
        if (s.state != OD_RTK_OTA_VERIFIED) {
            return reply(out, 0x04u, OD_RTK_OTA_E_STATE, 0u);
        }
        if (!od_rtk_flash_supply_ok()) {
            return reply(out, 0x04u, OD_RTK_OTA_E_SUPPLY, 0u);
        }
        s.state = OD_RTK_OTA_INSTALLING;
        s.install_due = false; /* armed by the next service() call, which knows the time */
        return reply(out, 0x04u, OD_RTK_OTA_OK, s.len);
    case 0x05u:
        out[0] = 0x85u;
        out[1] = (uint8_t)s.state;
        wr32(&out[2], s.next);
        wr32(&out[6], s.len);
        out[10] = (uint8_t)s.err;
        out[11] = od_rtk_ota_app_boot_cause();
        out[12] = 0xFFu;
        return 13u;
    case 0x06u:
        if (s.state == OD_RTK_OTA_INSTALLING) {
            return reply(out, 0x06u, OD_RTK_OTA_E_STATE, 0u);
        }
        od_rtk_ota_reset();
        return reply(out, 0x06u, OD_RTK_OTA_OK, 0u);
    default:
        return reply(out, data[0] & 0x7Fu, OD_RTK_OTA_E_OPCODE, 0u);
    }
}

static void verify_step(void)
{
    uint8_t buf[64], got[32];
    const uint32_t end = s.next + VERIFY_STEP < s.len ? s.next + VERIFY_STEP : s.len;

    while (s.next < end) {
        const uint32_t n = end - s.next < sizeof buf ? end - s.next : (uint32_t)sizeof buf;

        if (!od_rtk_flash_read(OD_RTK_STAGE_BASE + s.next, buf, n)) {
            fail(OD_RTK_OTA_E_FLASH);
            notify(0x03u, OD_RTK_OTA_E_FLASH, s.next);
            return;
        }
        br_sha256_update(&s_hash, buf, n);
        s.next += n;
    }
    if (s.next < s.len) {
        return;
    }
    br_sha256_out(&s_hash, got);
    if (memcmp(got, s.sha, sizeof got) != 0) {
        fail(OD_RTK_OTA_E_HASH);
        notify(0x03u, OD_RTK_OTA_E_HASH, 0u);
        return;
    }
    s.state = OD_RTK_OTA_VERIFIED;
    notify(0x03u, OD_RTK_OTA_OK, s.len);
}

void od_rtk_ota_service(uint32_t now_ms)
{
    switch (s.state) {
    case OD_RTK_OTA_ERASING:
        if (!od_rtk_flash_supply_ok()) {
            fail(OD_RTK_OTA_E_SUPPLY);
            notify(0x01u, OD_RTK_OTA_E_SUPPLY, s.next);
            return;
        }
        if (!od_rtk_flash_erase(OD_RTK_STAGE_BASE + s.next)) {
            fail(OD_RTK_OTA_E_FLASH);
            notify(0x01u, OD_RTK_OTA_E_FLASH, s.next);
            return;
        }
        s.next += OD_RTK_SECTOR;
        if (s.next >= s.len) {
            s.state = OD_RTK_OTA_RECEIVING;
            s.next = 0u;
            notify(0x01u, OD_RTK_OTA_OK, s.len);
        }
        return;
    case OD_RTK_OTA_VERIFYING:
        verify_step();
        return;
    case OD_RTK_OTA_INSTALLING:
        if (!s.install_due) {
            s.install_due = true;
            s.install_at = now_ms + INSTALL_DELAY_MS;
            return;
        }
        if ((int32_t)(now_ms - s.install_at) >= 0) {
            /* The last chance to refuse: after this the running image is erased. */
            if (!od_rtk_flash_supply_ok()) {
                s.state = OD_RTK_OTA_VERIFIED;
                s.install_due = false;
                notify(0x04u, OD_RTK_OTA_E_SUPPLY, 0u);
                return;
            }
            od_rtk_ota_app_install(s.len, s.sha);
        }
        return;
    default:
        return;
    }
}
