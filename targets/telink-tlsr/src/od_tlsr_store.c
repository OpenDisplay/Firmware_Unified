/* Two-bank record store (od_tlsr_store.h), and od_hal_nvs / od_hal_secret over it.
 * Plain C over od_tlsr_flash.h, no SDK header: tests/host/tlsr_store_test.c runs this file
 * against a simulated flash that loses power after every possible operation. */
#include "od_tlsr_store.h"

#include "od_config_store.h"
#if OD_CAP_BLE_CLAIM
#include "od_factory_reset.h"
#endif
#include "od_hal_nvs.h"
#include "od_hal_secret.h"
#include "od_tlsr_flash.h"
#include "od_tlsr_layout.h"

#include <string.h>

#define STORE_MAGIC 0x3153444Fu /* "ODS1" little-endian */
#define CHUNK       64u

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

#if OD_CAP_BLE_CLAIM
/* Boolean reset consumers can mistake I/O failure for absence and proceed
 * with a destructive update. A volatile fallback MAC is also unsafe for
 * ownership. Keep the store unavailable until reboot in either case. */
static bool s_blocked;
static bool s_reset_blocked, s_config_corrupt;

void od_tlsr_store_block_reset(bool corrupt)
{
    s_reset_blocked = true;
    s_config_corrupt = corrupt;
}

void od_tlsr_store_block(void)
{
    s_blocked = true;
}

bool od_hal_secret_idle(void)
{
    return !s_blocked && od_tlsr_flash_idle();
}

/* 1 when the payload matches the header's CRC, 0 when not, -1 on a failed read. */
static int payload_valid(uint32_t base, const uint8_t *hdr, uint32_t len)
{
    uint8_t buf[CHUNK];
    uint32_t crc = od_config_store_crc32_update(0u, hdr + 4, 8u);
    for (uint32_t off = 0; off < len; off += CHUNK) {
        uint32_t n = len - off < CHUNK ? len - off : CHUNK;
        if (!od_tlsr_flash_checked(base + OD_TLSR_STORE_HDR + off, buf, n)) return -1;
        crc = od_config_store_crc32_update(crc, buf, n);
    }
    return crc == rd32(hdr + 12);
}

/* Another firmware's bytes, not a damaged record of ours: neither what a cut program of the magic
 * leaves nor within four wrong bits of it. */
static bool foreign(uint32_t magic)
{
    uint32_t wrong = magic ^ STORE_MAGIC;

    for (unsigned i = 0; i < 4u; ++i) wrong &= wrong - 1u;
    return wrong != 0u && (magic & STORE_MAGIC) != STORE_MAGIC;
}

/* Only erased magic proves nonpublication; any other bank that is not a valid record is
 * what a cut erase or a cut magic program left. An erase only ever runs on the bank that is
 * not newest, so its leftovers are ignored and the next write reuses that bank. A magic
 * program starts only once the rest of the record verified, so a partial magic over an
 * intact record of the next seq is finished, and reads the same on every later boot. A full
 * magic whose seq could still read as the next one (historic writers programmed the whole
 * header together, or the newest record is damaged) blocks the store. So do two banks that hold
 * no valid record, unless none of them is ours: then the store is empty. */
static bool scan(struct od_tlsr_store *s)
{
    uint8_t hdr[OD_TLSR_STORE_HDR];
    uint32_t tmagic = 0, tseq = 0;
    int torn, tok = 0;
    unsigned bad, ours;
    bool finished = false;

again:
    s->valid = false;
    s->cur = -1;
    torn = -1;
    bad = ours = 0;
    if (s_blocked) return false;
    for (int i = 0; i < 2; ++i) {
        uint32_t base = s->bank[i];
        if (!od_tlsr_flash_checked(base, hdr, sizeof hdr)) return false;
        uint32_t magic = rd32(hdr), seq = rd32(hdr + 4), len = rd32(hdr + 8);
        if (magic == UINT32_MAX) continue;
        int ok = len > s->bank_size - sizeof hdr ? 0 : payload_valid(base, hdr, len);
        if (ok < 0) return false;
        if (magic != STORE_MAGIC || !seq || seq == UINT32_MAX || !ok) {
            ++bad;
            if (ok || !foreign(magic)) {
                if (ours++) return false;
            } else if (torn >= 0) {
                continue;
            }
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
            if (finished || !od_tlsr_flash_supply_ok() ||
                !od_tlsr_flash_program(s->bank[torn], hdr, 4)) return false;
            finished = true;
            goto again;
        }
        if (bad == 2u ? ours != 0u : tmagic == STORE_MAGIC && (tseq & next) == next) {
            return false;
        }
    }
    s->valid = true;
    return true;
}

static bool erase_bank(const struct od_tlsr_store *s, uint32_t base)
{
    uint8_t buf[CHUNK];

    for (uint32_t off = 0; off < s->bank_size; off += CHUNK) {
        if (off % OD_TLSR_SECTOR == 0 && !od_tlsr_flash_erase(base + off)) return false;
        if (!od_tlsr_flash_checked(base + off, buf, sizeof buf)) return false;
        for (unsigned i = 0; i < sizeof buf; ++i) {
            if (buf[i] != 0xff) return false;
        }
    }
    return true;
}

/* Purge streams the verified live bank through the same publication path. */
static int publish(struct od_tlsr_store *s, const uint8_t *data, uint32_t len, bool purge)
{
    uint8_t hdr[OD_TLSR_STORE_HDR], copy[CHUNK], got[CHUNK];

    if (!od_tlsr_flash_supply_ok() || !scan(s)) return -2;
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
        if (purge && !od_tlsr_flash_checked(s->bank[s->cur] + sizeof hdr + off, copy, n)) return -2;
        crc = od_config_store_crc32_update(crc, chunk, n);
        if (!od_tlsr_flash_program(addr, chunk, n) || !od_tlsr_flash_checked(addr, got, n) ||
            memcmp(got, chunk, n) != 0) return -2;
    }
    wr32(hdr + 12, crc);
    if (!od_tlsr_flash_program(dst + 4, hdr + 4, sizeof hdr - 4) ||
        !od_tlsr_flash_checked(dst, got, sizeof hdr) || memcmp(hdr, got, sizeof hdr) != 0) return -2;
    wr32(hdr, STORE_MAGIC);
    return od_tlsr_flash_program(dst, hdr, 4) && scan(s) && s->cur >= 0 &&
           s->seq == seq && s->len == len ? 0 : -2;
}

int od_tlsr_store_write(struct od_tlsr_store *s, const void *data, uint32_t len)
{
    if (len > s->bank_size - OD_TLSR_STORE_HDR || (len && !data)) return -2;
    return publish(s, data, len, false);
}

int od_tlsr_store_purge(struct od_tlsr_store *s)
{
    return publish(s, NULL, 0, true);
}
#else
/* CRC over header bytes 4..11 (seq, len) and then the payload as stored in flash. */
static uint32_t crc_of_bank(uint32_t base, const uint8_t hdr[OD_TLSR_STORE_HDR], uint32_t len)
{
    uint8_t buf[CHUNK];
    uint32_t crc = od_config_store_crc32_update(0u, &hdr[4], 8u);
    uint32_t off = 0u;

    while (off < len) {
        uint32_t n = len - off < CHUNK ? len - off : CHUNK;
        od_tlsr_flash_read(base + OD_TLSR_STORE_HDR + off, buf, n);
        crc = od_config_store_crc32_update(crc, buf, n);
        off += n;
    }
    return crc;
}

/* A bank's record if it is complete and intact. */
static bool bank_valid(const struct od_tlsr_store *s, int i, uint32_t *seq, uint32_t *len)
{
    uint8_t hdr[OD_TLSR_STORE_HDR];
    uint32_t l;

    od_tlsr_flash_read(s->bank[i], hdr, sizeof hdr);
    if (rd32(hdr) != STORE_MAGIC) {
        return false;
    }
    l = rd32(&hdr[8]);
    if (l > s->bank_size - OD_TLSR_STORE_HDR || rd32(&hdr[4]) == 0xFFFFFFFFu) {
        return false;
    }
    if (crc_of_bank(s->bank[i], hdr, l) != rd32(&hdr[12])) {
        return false;
    }
    *seq = rd32(&hdr[4]);
    *len = l;
    return true;
}

static void scan(struct od_tlsr_store *s)
{
    uint32_t seq[2], len[2];
    bool ok0, ok1;

    if (s->valid) {
        return;
    }
    ok0 = bank_valid(s, 0, &seq[0], &len[0]);
    ok1 = bank_valid(s, 1, &seq[1], &len[1]);
    if (ok0 && ok1) {
        s->cur = (int8_t)(seq[1] > seq[0] ? 1 : 0);
    } else if (ok0 || ok1) {
        s->cur = (int8_t)(ok1 ? 1 : 0);
    } else {
        s->cur = -1;
    }
    if (s->cur >= 0) {
        s->seq = seq[s->cur];
        s->len = len[s->cur];
    }
    s->valid = true;
}

int od_tlsr_store_write(struct od_tlsr_store *s, const void *data, uint32_t len)
{
    uint8_t hdr[OD_TLSR_STORE_HDR];
    uint32_t seq, target, off, got_seq = 0u, got_len = 0u;
    int dst;

    if (len > s->bank_size - OD_TLSR_STORE_HDR || (len != 0u && data == NULL) ||
        !od_tlsr_flash_supply_ok()) {
        return -2;
    }
    scan(s);
    dst = s->cur == 0 ? 1 : 0;
    seq = s->cur >= 0 ? s->seq + 1u : 1u;
    target = s->bank[dst];
    s->valid = false; /* re-read the medium after this, whatever happens */

    for (off = 0u; off < s->bank_size; off += OD_TLSR_SECTOR) {
        if (!od_tlsr_flash_erase(target + off)) {
            return -2;
        }
    }
    if (len != 0u && !od_tlsr_flash_program(target + OD_TLSR_STORE_HDR, (const uint8_t *)data, len)) {
        return -2;
    }
    wr32(hdr, STORE_MAGIC);
    wr32(&hdr[4], seq);
    wr32(&hdr[8], len);
    wr32(&hdr[12], crc_of_bank(target, hdr, len));
    /* The payload as read back is what the CRC covers, so a program that did not take shows
     * up as a mismatch against the caller's bytes below rather than as a valid record. */
    if (len != 0u) {
        uint8_t buf[CHUNK];
        for (off = 0u; off < len; off += CHUNK) {
            uint32_t n = len - off < CHUNK ? len - off : CHUNK;
            od_tlsr_flash_read(target + OD_TLSR_STORE_HDR + off, buf, n);
            if (memcmp(buf, (const uint8_t *)data + off, n) != 0) {
                return -2;
            }
        }
    }
    if (!od_tlsr_flash_program(target, hdr, sizeof hdr)) {
        return -2;
    }
    if (!bank_valid(s, dst, &got_seq, &got_len) || got_seq != seq || got_len != len) {
        return -2;
    }
    return 0;
}

/* Destroy the superseded copy: the bank that is not newest still holds the previous record.
 * Copying the live record over it (a write with seq + 1) leaves only current bytes in both
 * banks, through the same power-safe write path. With nothing live, both banks are erased. */
int od_tlsr_store_purge(struct od_tlsr_store *s)
{
    uint8_t hdr[OD_TLSR_STORE_HDR], buf[CHUNK];
    uint32_t off, src, dst, got_seq = 0u, got_len = 0u;
    int i;

    if (!od_tlsr_flash_supply_ok()) {
        return -2;
    }
    scan(s);
    s->valid = false;
    if (s->cur < 0) {
        for (i = 0; i < 2; ++i) {
            for (off = 0u; off < s->bank_size; off += OD_TLSR_SECTOR) {
                if (!od_tlsr_flash_erase(s->bank[i] + off)) {
                    return -2;
                }
            }
        }
        return 0;
    }
    src = s->bank[s->cur];
    i = s->cur == 0 ? 1 : 0;
    dst = s->bank[i];
    for (off = 0u; off < s->bank_size; off += OD_TLSR_SECTOR) {
        if (!od_tlsr_flash_erase(dst + off)) {
            return -2;
        }
    }
    for (off = 0u; off < s->len; off += CHUNK) {
        uint32_t n = s->len - off < CHUNK ? s->len - off : CHUNK;
        od_tlsr_flash_read(src + OD_TLSR_STORE_HDR + off, buf, n);
        if (!od_tlsr_flash_program(dst + OD_TLSR_STORE_HDR + off, buf, n)) {
            return -2;
        }
    }
    wr32(hdr, STORE_MAGIC);
    wr32(&hdr[4], s->seq + 1u);
    wr32(&hdr[8], s->len);
    wr32(&hdr[12], crc_of_bank(dst, hdr, s->len));
    if (!od_tlsr_flash_program(dst, hdr, sizeof hdr) ||
        !bank_valid(s, i, &got_seq, &got_len) || got_seq != s->seq + 1u) {
        return -2;
    }
    return 0;
}

#endif

int od_tlsr_store_len(struct od_tlsr_store *s, uint32_t *len)
{
    *len = 0u;
#if OD_CAP_BLE_CLAIM
    if (!scan(s)) return -2;
#else
    scan(s);
#endif
    if (s->cur < 0 || s->len == 0u) {
        return -1;
    }
    *len = s->len;
    return 0;
}

int od_tlsr_store_read(struct od_tlsr_store *s, uint32_t off, void *buf, uint32_t len)
{
    uint32_t have;
    int rc = od_tlsr_store_len(s, &have);
    if (rc != 0) {
        return rc;
    }
    if (off > have || len > have - off) {
        return -3;
    }
#if OD_CAP_BLE_CLAIM
    return od_tlsr_flash_checked(s->bank[s->cur] + OD_TLSR_STORE_HDR + off, buf, len) ? 0 : -2;
#else
    od_tlsr_flash_read(s->bank[s->cur] + OD_TLSR_STORE_HDR + off, (uint8_t *)buf, len);
    return 0;
#endif
}

/* ---- od_hal_nvs: the config record ---- */

static struct od_tlsr_store s_cfg = {
    { OD_TLSR_CFG_BANK_A, OD_TLSR_CFG_BANK_B }, OD_TLSR_CFG_BANK_SIZE, false, -1, 0u, 0u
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
    int rc = od_tlsr_store_len(&s_cfg, len_out);
    return rc == 0 ? OD_HAL_NVS_OK : rc == -1 ? OD_HAL_NVS_ENOENT : OD_HAL_NVS_EIO;
}

int od_hal_nvs_read(uint32_t offset, void *buf, uint32_t len)
{
    int rc;

    if (buf == NULL && len != 0u) {
        return OD_HAL_NVS_EIO;
    }
    rc = od_tlsr_store_read(&s_cfg, offset, buf, len);
    if (rc == -2) return OD_HAL_NVS_EIO;
    return rc == 0 ? OD_HAL_NVS_OK : rc == -1 ? OD_HAL_NVS_ENOENT : OD_HAL_NVS_E2BIG;
}

int od_hal_nvs_write(const void *record, uint32_t len)
{
    if (record == NULL || len == 0u) {
        return OD_HAL_NVS_EIO;
    }
    return od_tlsr_store_write(&s_cfg, record, len) == 0 ? OD_HAL_NVS_OK : OD_HAL_NVS_EIO;
}

int od_hal_nvs_erase(void)
{
    uint32_t len;
    int rc = od_tlsr_store_len(&s_cfg, &len);
    if (rc != 0) {
        return rc == -1 ? OD_HAL_NVS_OK : OD_HAL_NVS_EIO;
    }
    return od_tlsr_store_write(&s_cfg, NULL, 0u) == 0 ? OD_HAL_NVS_OK : OD_HAL_NVS_EIO;
}

/* ---- od_hal_secret: the three SEC2 records, one store record holding all of them ----
 * Per id: a length byte (0 = absent) and up to SECRET_CAP bytes. One write rewrites the whole
 * record, so each id's update is as atomic as the store's. After them, only on a tag that has
 * needed one, the fallback address: a length byte (6) and the address. Without it the record
 * is SECRET_REC bytes, as on every tag before the slot existed. */

#define SECRET_IDS 3u
#define SECRET_CAP 32u
#define SECRET_REC (SECRET_IDS * (1u + SECRET_CAP))
#define MAC_SLOT   7u
#define SECRET_REC_MAC (SECRET_REC + MAC_SLOT)

static struct od_tlsr_store s_sec = {
    { OD_TLSR_SEC_BANK_A, OD_TLSR_SEC_BANK_B }, OD_TLSR_SEC_BANK_SIZE, false, -1, 0u, 0u
};

#if OD_CAP_BLE_CLAIM
static enum od_secret_status secret_snapshot(uint8_t rec[SECRET_REC_MAC])
{
    memset(rec, 0, SECRET_REC_MAC);
    if (!scan(&s_sec)) return OD_SECRET_IO;
    if (s_sec.cur < 0) return OD_SECRET_OK;
    if (s_sec.len != SECRET_REC && s_sec.len != SECRET_REC_MAC) return OD_SECRET_MALFORMED;
    if (!od_tlsr_flash_checked(s_sec.bank[s_sec.cur] + OD_TLSR_STORE_HDR, rec, s_sec.len))
        return OD_SECRET_IO;
    if (s_sec.len == SECRET_REC_MAC && rec[SECRET_REC] != 6u) return OD_SECRET_MALFORMED;
    return OD_SECRET_OK;
}

static bool secret_load(uint8_t rec[SECRET_REC_MAC])
{
    return secret_snapshot(rec) == OD_SECRET_OK;
}
#else
static bool secret_load(uint8_t rec[SECRET_REC_MAC])
{
    uint32_t len;
    int rc = od_tlsr_store_len(&s_sec, &len);

    memset(rec, 0, SECRET_REC_MAC);
    if (rc != 0) {
        return true; /* nothing stored: every id absent */
    }
    if (len != SECRET_REC && len != SECRET_REC_MAC) {
        return false;
    }
    return od_tlsr_store_read(&s_sec, 0u, rec, len) == 0;
}

#endif

static bool secret_save(const uint8_t rec[SECRET_REC_MAC])
{
    const uint32_t len = rec[SECRET_REC] != 0u ? SECRET_REC_MAC : SECRET_REC;

    return od_tlsr_store_write(&s_sec, rec, len) == 0;
}

#if !OD_CAP_BLE_CLAIM
/* A status-less flash read cannot distinguish an erased or torn bank from
 * a failed read hiding a newer publication. Only two intact generations
 * establish which combined record may be read or replaced. */
static enum od_secret_status secret_snapshot(uint8_t rec[SECRET_REC_MAC])
{
    uint32_t seq[2], len[2], n, crc;
    uint8_t hdr[OD_TLSR_STORE_HDR];
    int cur;

    s_sec.valid = false;
    if (!bank_valid(&s_sec, 0, &seq[0], &len[0]) ||
        !bank_valid(&s_sec, 1, &seq[1], &len[1])) {
        return OD_SECRET_IO;
    }
    cur = seq[1] > seq[0] ? 1 : 0;
    if (seq[cur] != seq[1 - cur] + 1u) {
        return OD_SECRET_IO;
    }
    n = len[cur];
    if (n != SECRET_REC && n != SECRET_REC_MAC) {
        return OD_SECRET_MALFORMED;
    }
    memset(rec, 0, SECRET_REC_MAC);
    od_tlsr_flash_read(s_sec.bank[cur], hdr, sizeof hdr);
    od_tlsr_flash_read(s_sec.bank[cur] + OD_TLSR_STORE_HDR, rec, n);
    crc = od_config_store_crc32_update(0u, &hdr[4], 8u);
    if (rd32(hdr) != STORE_MAGIC || rd32(&hdr[4]) != seq[cur] || rd32(&hdr[8]) != n ||
        od_config_store_crc32_update(crc, rec, n) != rd32(&hdr[12])) {
        return OD_SECRET_IO;
    }
    if (n == SECRET_REC_MAC && rec[SECRET_REC] != 6u) {
        return OD_SECRET_MALFORMED;
    }
    s_sec.cur = (int8_t)cur;
    s_sec.seq = seq[cur];
    s_sec.len = n;
    s_sec.valid = true;
    return OD_SECRET_OK;
}

#endif

static void secret_clear(volatile uint8_t *rec)
{
    for (unsigned i = 0; i < SECRET_REC_MAC; ++i) {
        rec[i] = 0;
    }
}

enum od_secret_status od_hal_secret_lookup(enum od_hal_secret_id id, uint8_t *buf, uint16_t len)
{
    uint8_t rec[SECRET_REC_MAC];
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
    uint8_t rec[SECRET_REC_MAC];
    enum od_secret_status status;

    if (buf == NULL || (unsigned)id >= SECRET_IDS || !len || len > SECRET_CAP) {
        return OD_SECRET_IO;
    }
    status = secret_snapshot(rec);
#if OD_CAP_BLE_CLAIM
    /* A damaged config cannot supply NO_RESET_PATTERN. Require an absent
     * owner key for a new reset, and never start one on a failed read. */
    if (status == OD_SECRET_OK && id == OD_HAL_SECRET_MARKER && s_reset_blocked &&
        (!s_config_corrupt || rec[0]) && !od_fr_pending(NULL)) status = OD_SECRET_IO;
#endif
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
#if OD_CAP_BLE_CLAIM
    enum od_secret_status status = od_hal_secret_lookup(id, buf, len);
    if (status == OD_SECRET_IO && (unsigned)id < SECRET_IDS) s_blocked = true;
    return status == OD_SECRET_OK;
#else
    uint8_t rec[SECRET_REC_MAC];
    const uint8_t *slot;

    if (buf == NULL || (unsigned)id >= SECRET_IDS || !secret_load(rec)) {
        return false;
    }
    slot = &rec[(unsigned)id * (1u + SECRET_CAP)];
    if (slot[0] == 0u || slot[0] != len) {
        return false;
    }
    memcpy(buf, &slot[1], len);
    return true;
#endif
}

static bool secret_store(enum od_hal_secret_id id, const uint8_t *buf, uint16_t len)
{
    uint8_t rec[SECRET_REC_MAC];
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
#if OD_CAP_BLE_CLAIM
    return od_hal_secret_put(id, buf, len) == OD_SECRET_OK;
#else
    return buf != NULL && len != 0u && secret_store(id, buf, len);
#endif
}

bool od_hal_secret_erase(enum od_hal_secret_id id)
{
    return secret_store(id, NULL, 0u);
}

static bool mac_load(uint8_t rec[SECRET_REC_MAC])
{
    bool loaded = secret_load(rec);
#if OD_CAP_BLE_CLAIM
    if (!loaded) s_blocked = true;
#endif
    return loaded;
}

bool od_tlsr_store_mac_read(uint8_t mac[6])
{
    uint8_t rec[SECRET_REC_MAC];

    if (mac == NULL || !mac_load(rec)) return false;
    if (rec[SECRET_REC] != 6u) {
        return false;
    }
    memcpy(mac, &rec[SECRET_REC + 1u], 6u);
    return true;
}

bool od_tlsr_store_mac_write(const uint8_t mac[6])
{
    uint8_t rec[SECRET_REC_MAC];

    if (mac == NULL || !mac_load(rec)) return false;
    if (rec[SECRET_REC] == 6u && memcmp(&rec[SECRET_REC + 1u], mac, 6u) == 0) {
        return true;
    }
#if OD_CAP_BLE_CLAIM
    /* A failed fallback lookup must never replace a retained identity. */
    if (rec[SECRET_REC] != 0u) {
        s_blocked = true;
        return false;
    }
#endif
    rec[SECRET_REC] = 6u;
    memcpy(&rec[SECRET_REC + 1u], mac, 6u);
    bool saved = secret_save(rec);
#if OD_CAP_BLE_CLAIM
    if (!saved) s_blocked = true;
#endif
    return saved;
}

int od_tlsr_store_purge_all(void)
{
#if OD_CAP_BLE_CLAIM
    uint8_t rec[SECRET_REC_MAC];
    if (!secret_load(rec)) return -2;
    secret_clear(rec);
    if (od_tlsr_store_purge(&s_cfg) != 0) return -2;
    return od_tlsr_store_purge(&s_sec);
#else
    int a = od_tlsr_store_purge(&s_cfg);
    int b = od_tlsr_store_purge(&s_sec);
    return (a == 0 && b == 0) ? 0 : -2;
#endif
}
