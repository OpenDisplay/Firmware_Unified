/* Two-bank record store (od_rtk_store.h), and od_hal_nvs / od_hal_secret over it: the same
 * format and publication order as targets/telink-tlsr/src/od_tlsr_store.c (whose host test
 * cuts power after every flash operation), over od_rtk_flash.h. Plain C: no SDK header beyond
 * the layout in config/flash_map.h.
 *
 * Only an erased header proves a bank was never published. A bank in the region holding
 * anything else that is not a valid record (data some other firmware left there) makes the
 * store report I/O; SEC2 then stays boot-uncertain and answers only SEC_STATUS until the region
 * is erased. */
#include "od_rtk_store.h"

#include "od_config_store.h"
#include "od_factory_reset.h"
#include "od_hal_nvs.h"
#include "od_hal_secret.h"
#include "od_rtk_flash.h"
#include "od_rtk_layout.h"
#include "od_rtk_log.h"

#include <string.h>

#define STORE_MAGIC 0x3153444Fu /* "ODS1" little-endian */
#define CHUNK       64u

OD_STATIC_ASSERT(OD_RTK_STORE_HDR + OD_CONFIG_STORE_MAX_RECORD <= OD_RTK_CFG_BANK_SIZE,
                 "a full config record fits one config bank");

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

/* Boolean reset consumers can mistake I/O failure for absence and proceed
 * with a destructive update. Keep the store unavailable until reboot then. */
static bool s_blocked;
static bool s_reset_blocked;

void od_rtk_store_block_reset(void)
{
    s_reset_blocked = true;
}

bool od_hal_secret_idle(void)
{
    return !s_blocked && od_rtk_flash_idle();
}

/* 1 when the payload matches the header's CRC, 0 when not, -1 on a failed read. */
static int payload_valid(uint32_t base, const uint8_t *hdr, uint32_t len)
{
    uint8_t buf[CHUNK];
    uint32_t crc = od_config_store_crc32_update(0u, hdr + 4, 8u);
    for (uint32_t off = 0; off < len; off += CHUNK) {
        uint32_t n = len - off < CHUNK ? len - off : CHUNK;
        if (!od_rtk_flash_checked(base + OD_RTK_STORE_HDR + off, buf, n)) return -1;
        crc = od_config_store_crc32_update(crc, buf, n);
    }
    return crc == rd32(hdr + 12);
}

/* Only erased magic proves nonpublication; any other bank that is not a valid record is
 * what a cut erase or a cut magic program left. An erase only ever runs on the bank that is
 * not newest, so its leftovers are ignored and the next write reuses that bank. A magic
 * program starts only once the rest of the record verified, so a partial magic over an
 * intact record of the next seq is finished, and reads the same on every later boot. A full
 * magic whose seq could still read as the next one (historic writers programmed the whole
 * header together, or the newest record is damaged) blocks the store. */
static bool scan(struct od_rtk_store *s)
{
    uint8_t hdr[OD_RTK_STORE_HDR];
    uint32_t tmagic = 0, tseq = 0;
    int torn, tok = 0;
    bool finished = false;

again:
    s->valid = false;
    s->cur = -1;
    torn = -1;
    if (s_blocked) return false;
    for (int i = 0; i < 2; ++i) {
        uint32_t base = s->bank[i];
        if (!od_rtk_flash_checked(base, hdr, sizeof hdr)) return false;
        uint32_t magic = rd32(hdr), seq = rd32(hdr + 4), len = rd32(hdr + 8);
        if (magic == UINT32_MAX) continue;
        int ok = len > s->bank_size - sizeof hdr ? 0 : payload_valid(base, hdr, len);
        if (ok < 0) return false;
        if (magic != STORE_MAGIC || !seq || seq == UINT32_MAX || !ok) {
            if (torn >= 0) return false;
            torn = i;
            tmagic = magic;
            tseq = seq;
            tok = ok;
            continue;
        }
        if (s->cur >= 0) {
            if (seq + 1u == s->seq) continue;
            if (seq != s->seq + 1u) return false;
        }
        s->cur = (int8_t)i;
        s->seq = seq;
        s->len = len;
    }
    if (torn >= 0) {
        uint32_t next = s->cur >= 0 ? s->seq + 1u : 1u;
        if ((tmagic & STORE_MAGIC) == STORE_MAGIC && tseq == next && tok) {
            wr32(hdr, STORE_MAGIC);
            if (finished || !od_rtk_flash_supply_ok() ||
                !od_rtk_flash_program(s->bank[torn], hdr, 4)) return false;
            finished = true;
            goto again;
        }
        if (tmagic == STORE_MAGIC && (tseq & next) == next) {
            return false;
        }
    }
    s->valid = true;
    return true;
}

static bool erase_bank(const struct od_rtk_store *s, uint32_t base)
{
    uint8_t buf[CHUNK];

    for (uint32_t off = 0; off < s->bank_size; off += CHUNK) {
        if (off % OD_RTK_SECTOR == 0 && !od_rtk_flash_erase(base + off)) return false;
        if (!od_rtk_flash_checked(base + off, buf, sizeof buf)) return false;
        for (unsigned i = 0; i < sizeof buf; ++i) {
            if (buf[i] != 0xff) return false;
        }
    }
    return true;
}

/* Purge streams the verified live bank through the same publication path. */
static int publish(struct od_rtk_store *s, const uint8_t *data, uint32_t len, bool purge)
{
    uint8_t hdr[OD_RTK_STORE_HDR], copy[CHUNK], got[CHUNK];

    if (!od_rtk_flash_supply_ok() || !scan(s)) return -2;
    s->valid = false;
    if (purge) {
        if (s->cur < 0) return erase_bank(s, s->bank[0]) && erase_bank(s, s->bank[1]) ? 0 : -2;
        len = s->len;
    }
    uint32_t dst = s->bank[s->cur == 0 ? 1 : 0];
    uint32_t seq = s->cur < 0 ? 1u : s->seq + 1u;
    if (seq == UINT32_MAX || !erase_bank(s, dst)) return -2;
    wr32(hdr, UINT32_MAX);
    wr32(hdr + 4, seq);
    wr32(hdr + 8, len);
    uint32_t crc = od_config_store_crc32_update(0u, hdr + 4, 8u);
    for (uint32_t off = 0; off < len; off += CHUNK) {
        uint32_t n = len - off < CHUNK ? len - off : CHUNK;
        uint32_t addr = dst + sizeof hdr + off;
        const uint8_t *chunk = purge ? copy : data + off;
        if (purge && !od_rtk_flash_checked(s->bank[s->cur] + sizeof hdr + off, copy, n)) return -2;
        crc = od_config_store_crc32_update(crc, chunk, n);
        if (!od_rtk_flash_program(addr, chunk, n) || !od_rtk_flash_checked(addr, got, n) ||
            memcmp(got, chunk, n) != 0) return -2;
    }
    wr32(hdr + 12, crc);
    if (!od_rtk_flash_program(dst + 4, hdr + 4, sizeof hdr - 4) ||
        !od_rtk_flash_checked(dst, got, sizeof hdr) || memcmp(hdr, got, sizeof hdr) != 0) return -2;
    wr32(hdr, STORE_MAGIC);
    return od_rtk_flash_program(dst, hdr, 4) && scan(s) && s->cur >= 0 &&
           s->seq == seq && s->len == len ? 0 : -2;
}

int od_rtk_store_write(struct od_rtk_store *s, const void *data, uint32_t len)
{
    if (len > s->bank_size - OD_RTK_STORE_HDR || (len && !data)) return -2;
    return publish(s, data, len, false);
}

int od_rtk_store_purge(struct od_rtk_store *s)
{
    return publish(s, NULL, 0, true);
}

int od_rtk_store_len(struct od_rtk_store *s, uint32_t *len)
{
    *len = 0u;
    if (!scan(s)) return -2;
    if (s->cur < 0 || s->len == 0u) {
        return -1;
    }
    *len = s->len;
    return 0;
}

int od_rtk_store_read(struct od_rtk_store *s, uint32_t off, void *buf, uint32_t len)
{
    uint32_t have;
    int rc = od_rtk_store_len(s, &have);
    if (rc != 0) {
        return rc;
    }
    if (off > have || len > have - off) {
        return -3;
    }
    return od_rtk_flash_checked(s->bank[s->cur] + OD_RTK_STORE_HDR + off, buf, len) ? 0 : -2;
}

/* ---- od_hal_nvs: the config record ---- */

static struct od_rtk_store s_cfg = {
    { OD_RTK_CFG_BANK_A, OD_RTK_CFG_BANK_B }, OD_RTK_CFG_BANK_SIZE, false, -1, 0u, 0u
};

int od_hal_nvs_init(void)
{
    return OD_HAL_NVS_OK;
}

int od_hal_nvs_size(uint32_t *len_out)
{
    if (len_out == NULL) {
        return OD_HAL_NVS_EIO;
    }
    int rc = od_rtk_store_len(&s_cfg, len_out);
    return rc == 0 ? OD_HAL_NVS_OK : rc == -1 ? OD_HAL_NVS_ENOENT : OD_HAL_NVS_EIO;
}

int od_hal_nvs_read(uint32_t offset, void *buf, uint32_t len)
{
    int rc;

    if (buf == NULL && len != 0u) {
        return OD_HAL_NVS_EIO;
    }
    rc = od_rtk_store_read(&s_cfg, offset, buf, len);
    if (rc == -2) return OD_HAL_NVS_EIO;
    return rc == 0 ? OD_HAL_NVS_OK : rc == -1 ? OD_HAL_NVS_ENOENT : OD_HAL_NVS_E2BIG;
}

int od_hal_nvs_write(const void *record, uint32_t len)
{
    int rc;

    if (record == NULL || len == 0u) {
        return OD_HAL_NVS_EIO;
    }
    rc = od_rtk_store_write(&s_cfg, record, len);
    od_rtk_log("od: nvs write %lu rc %d seq %lu\n", (unsigned long)len, rc,
               (unsigned long)s_cfg.seq);
    return rc == 0 ? OD_HAL_NVS_OK : OD_HAL_NVS_EIO;
}

int od_hal_nvs_erase(void)
{
    uint32_t len;
    int rc = od_rtk_store_len(&s_cfg, &len);
    if (rc != 0) {
        return rc == -1 ? OD_HAL_NVS_OK : OD_HAL_NVS_EIO;
    }
    rc = od_rtk_store_write(&s_cfg, NULL, 0u);
    od_rtk_log("od: nvs erase rc %d seq %lu\n", rc, (unsigned long)s_cfg.seq);
    return rc == 0 ? OD_HAL_NVS_OK : OD_HAL_NVS_EIO;
}

/* ---- od_hal_secret: the three SEC2 records, one store record holding all of them ----
 * Per id: a length byte (0 = absent) and up to SECRET_CAP bytes. One write rewrites the whole
 * record, so each id's update is as atomic as the store's. OS2B (claim buttons) is refused:
 * this board has none. After them, once one has been written, the random generator's persisted
 * seed (od_rtk_crypto_hw.c): a length byte (32) and the seed. Without it the record is
 * SECRET_REC bytes. */

#define SECRET_IDS 3u
#define SECRET_CAP 32u
#define SECRET_REC (SECRET_IDS * (1u + SECRET_CAP))
#define SEED_LEN   32u
#define SECRET_REC_SEED (SECRET_REC + 1u + SEED_LEN)

static struct od_rtk_store s_sec = {
    { OD_RTK_SEC_BANK_A, OD_RTK_SEC_BANK_B }, OD_RTK_SEC_BANK_SIZE, false, -1, 0u, 0u
};

static enum od_secret_status secret_snapshot(uint8_t rec[SECRET_REC_SEED])
{
    memset(rec, 0, SECRET_REC_SEED);
    if (!scan(&s_sec)) return OD_SECRET_IO;
    if (s_sec.cur < 0) return OD_SECRET_OK;
    if (s_sec.len != SECRET_REC && s_sec.len != SECRET_REC_SEED) return OD_SECRET_MALFORMED;
    if (!od_rtk_flash_checked(s_sec.bank[s_sec.cur] + OD_RTK_STORE_HDR, rec, s_sec.len))
        return OD_SECRET_IO;
    if (s_sec.len == SECRET_REC_SEED && rec[SECRET_REC] != SEED_LEN) return OD_SECRET_MALFORMED;
    return OD_SECRET_OK;
}

static bool secret_load(uint8_t rec[SECRET_REC_SEED])
{
    return secret_snapshot(rec) == OD_SECRET_OK;
}

static bool secret_save(const uint8_t rec[SECRET_REC_SEED])
{
    return od_rtk_store_write(&s_sec, rec,
                              rec[SECRET_REC] == SEED_LEN ? SECRET_REC_SEED : SECRET_REC) == 0;
}

static void secret_clear(volatile uint8_t *rec)
{
    for (unsigned i = 0; i < SECRET_REC_SEED; ++i) {
        rec[i] = 0;
    }
}

enum od_secret_status od_hal_secret_lookup(enum od_hal_secret_id id, uint8_t *buf, uint16_t len)
{
    uint8_t rec[SECRET_REC_SEED];
    enum od_secret_status status;

    if (buf == NULL || (unsigned)id >= SECRET_IDS || len > SECRET_CAP) {
        return OD_SECRET_IO;
    }
    status = secret_snapshot(rec);
    if (status == OD_SECRET_OK) {
        const uint8_t *slot = &rec[(unsigned)id * (1u + SECRET_CAP)];
        if (slot[0] == 0u) {
            status = OD_SECRET_MISSING;
        } else if (slot[0] != len) {
            status = OD_SECRET_MALFORMED;
        } else {
            memcpy(buf, slot + 1, len);
        }
    }
    secret_clear(rec);
    return status;
}

enum od_secret_status od_hal_secret_put(enum od_hal_secret_id id, const uint8_t *buf, uint16_t len)
{
    uint8_t rec[SECRET_REC_SEED];
    enum od_secret_status status;

    if (buf == NULL || (unsigned)id >= SECRET_IDS || !len || len > SECRET_CAP) {
        return OD_SECRET_IO;
    }
    /* A previously authorized reset may still advance its durable marker. */
    if (id == OD_HAL_SECRET_MARKER && s_reset_blocked && !od_fr_pending(NULL)) return OD_SECRET_IO;
    status = secret_snapshot(rec);
    if (status == OD_SECRET_OK) {
        uint8_t *slot = &rec[(unsigned)id * (1u + SECRET_CAP)];
        slot[0] = (uint8_t)len;
        memcpy(slot + 1, buf, len);
        memset(slot + 1 + len, 0, SECRET_CAP - len);
        status = secret_save(rec) ? OD_SECRET_OK : OD_SECRET_UNCERTAIN;
    }
    secret_clear(rec);
    return status;
}

bool od_hal_secret_read(enum od_hal_secret_id id, uint8_t *buf, uint16_t len)
{
    enum od_secret_status status = od_hal_secret_lookup(id, buf, len);
    if (status == OD_SECRET_IO && (unsigned)id < SECRET_IDS) s_blocked = true;
    return status == OD_SECRET_OK;
}

static bool secret_store(enum od_hal_secret_id id, const uint8_t *buf, uint16_t len)
{
    uint8_t rec[SECRET_REC_SEED];
    uint8_t *slot;

    if ((unsigned)id >= SECRET_IDS || len > SECRET_CAP || !secret_load(rec)) {
        return false;
    }
    slot = &rec[(unsigned)id * (1u + SECRET_CAP)];
    if (buf == NULL && slot[0] == 0u) {
        return true; /* erase of an absent id */
    }
    memset(slot, 0, 1u + SECRET_CAP);
    if (buf != NULL) {
        slot[0] = (uint8_t)len;
        memcpy(&slot[1], buf, len);
    }
    return secret_save(rec);
}

bool od_hal_secret_write(enum od_hal_secret_id id, const uint8_t *buf, uint16_t len)
{
    return od_hal_secret_put(id, buf, len) == OD_SECRET_OK;
}

bool od_hal_secret_erase(enum od_hal_secret_id id)
{
    return secret_store(id, NULL, 0u);
}

bool od_rtk_store_seed_read(uint8_t seed[32])
{
    uint8_t rec[SECRET_REC_SEED];
    bool ok = secret_load(rec) && rec[SECRET_REC] == SEED_LEN;

    if (ok) {
        memcpy(seed, &rec[SECRET_REC + 1u], SEED_LEN);
    }
    secret_clear(rec);
    return ok;
}

bool od_rtk_store_seed_write(const uint8_t seed[32])
{
    uint8_t rec[SECRET_REC_SEED];
    bool ok = secret_load(rec);

    if (ok) {
        rec[SECRET_REC] = SEED_LEN;
        memcpy(&rec[SECRET_REC + 1u], seed, SEED_LEN);
        ok = secret_save(rec);
    }
    secret_clear(rec);
    return ok;
}

int od_rtk_store_purge_all(void)
{
    uint8_t rec[SECRET_REC_SEED];
    int rc = -2;

    if (secret_load(rec) && od_rtk_store_purge(&s_cfg) == 0) rc = od_rtk_store_purge(&s_sec);
    secret_clear(rec);
    od_rtk_log("od: store purge rc %d\n", rc);
    return rc;
}

static void report_one(const char *name, struct od_rtk_store *st)
{
    uint32_t len = 0u;
    int rc = od_rtk_store_len(st, &len);

    od_rtk_log("od: %s rc %d seq %lu len %lu bank %d\n", name, rc,
               (unsigned long)(st->cur >= 0 ? st->seq : 0u), (unsigned long)len, (int)st->cur);
}

void od_rtk_store_report(void)
{
    report_one("nvs", &s_cfg);
    report_one("secrets", &s_sec);
}
