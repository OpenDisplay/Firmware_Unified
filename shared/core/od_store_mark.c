/* od_store_mark.c -- see od_store_mark.h. */
#include "od_store_mark.h"

#include <stddef.h>
#include <string.h>

#include "od_config_store.h"
#if OD_CAP_STORE_ADOPT
#include "od_hal_crypto.h"
#endif
#if OD_STORE_LEGACY_OWNER
#include "od_sec2_app.h"
#endif

/* Byte offsets of protocol 13.5. */
enum {
    MARK_MAGIC = 0u,
    MARK_VERSION = 4u,
    MARK_KIND = 5u,
    MARK_ZERO = 6u,
    MARK_DEVICE = 8u,
    MARK_NONCE = 24u,
    MARK_MEDIUM = 32u,
    MARK_BIND = 48u,
    MARK_RESERVED = 52u,
    MARK_CRC = 60u,
};

_Static_assert(OD_STORE_MARK_SIZE == 64u, "ownership mark wire size");
_Static_assert(MARK_CRC + 4u == OD_STORE_MARK_SIZE, "ownership mark layout");
_Static_assert(MARK_MEDIUM - MARK_DEVICE == OD_STORE_MARK_ID_SIZE + 8u,
               "ownership mark identities");
_Static_assert(OD_STORE_MARK_PAGE_SIZE * (OD_STORE_MARK_PAGE_LAST + 1u) == 4096u,
               "mark pages fill the format sector");
_Static_assert(OD_STORE_MARK_PAGE_FIRST >= 1u, "page 0 holds the layout prefix");

static void put32(uint8_t *p, uint32_t v)
{
    for (unsigned i = 0u; i < 4u; ++i) {
        p[i] = (uint8_t)(v >> (8u * i));
    }
}

static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static bool filled(const uint8_t *p, size_t n, uint8_t v)
{
    for (size_t i = 0u; i < n; ++i) {
        if (p[i] != v) {
            return false;
        }
    }
    return true;
}

void od_store_mark_encode(const od_store_mark_t *mark, uint8_t out[OD_STORE_MARK_SIZE])
{
    memset(out, 0, OD_STORE_MARK_SIZE);
    put32(&out[MARK_MAGIC], OD_STORE_MARK_MAGIC);
    out[MARK_VERSION] = OD_STORE_MARK_VERSION;
    out[MARK_KIND] = OD_STORE_MARK_ADOPTED;
    memcpy(&out[MARK_DEVICE], mark->device, OD_STORE_MARK_ID_SIZE);
    put32(&out[MARK_NONCE], (uint32_t)mark->nonce);
    put32(&out[MARK_NONCE + 4u], (uint32_t)(mark->nonce >> 32));
    memcpy(&out[MARK_MEDIUM], mark->medium, OD_STORE_MARK_ID_SIZE);
    put32(&out[MARK_BIND], mark->bind);
    put32(&out[MARK_CRC], od_config_store_crc32(out, MARK_CRC));
}

bool od_store_mark_decode(const uint8_t in[OD_STORE_MARK_SIZE], od_store_mark_t *out)
{
    if (get32(&in[MARK_MAGIC]) != OD_STORE_MARK_MAGIC ||
        in[MARK_VERSION] != OD_STORE_MARK_VERSION || in[MARK_KIND] != OD_STORE_MARK_ADOPTED ||
        !filled(&in[MARK_ZERO], 2u, 0u) ||
        !filled(&in[MARK_RESERVED], MARK_CRC - MARK_RESERVED, 0u) ||
        filled(&in[MARK_NONCE], 8u, 0u) ||
        get32(&in[MARK_CRC]) != od_config_store_crc32(in, MARK_CRC)) {
        return false;
    }
    memcpy(out->device, &in[MARK_DEVICE], OD_STORE_MARK_ID_SIZE);
    memcpy(out->medium, &in[MARK_MEDIUM], OD_STORE_MARK_ID_SIZE);
    out->nonce = (uint64_t)get32(&in[MARK_NONCE]) | ((uint64_t)get32(&in[MARK_NONCE + 4u]) << 32);
    out->bind = get32(&in[MARK_BIND]);
    return true;
}

uint32_t od_store_mark_bind_raw(const uint8_t prefix[OD_STORE_MARK_PREFIX_SIZE], uint32_t start,
                                uint32_t length)
{
    uint8_t bounds[8];
    put32(&bounds[0], start);
    put32(&bounds[4], length);
    return od_config_store_crc32_update(od_config_store_crc32(prefix, OD_STORE_MARK_PREFIX_SIZE),
                                        bounds, sizeof bounds);
}

uint32_t od_store_mark_bind_sd(uint64_t capacity, uint32_t serial)
{
    uint8_t key[12];
    put32(&key[0], (uint32_t)capacity);
    put32(&key[4], (uint32_t)(capacity >> 32));
    put32(&key[8], serial);
    return od_config_store_crc32(key, sizeof key);
}

uint64_t od_store_mark_adopted(const od_store_mark_t *mark,
                               const uint8_t device[OD_STORE_MARK_ID_SIZE],
                               const uint8_t medium[OD_STORE_MARK_ID_SIZE], uint32_t bind)
{
    if (mark == NULL || memcmp(mark->device, device, OD_STORE_MARK_ID_SIZE) != 0 ||
        memcmp(mark->medium, medium, OD_STORE_MARK_ID_SIZE) != 0 || mark->bind != bind) {
        return 0u;
    }
    return mark->nonce;
}

bool od_store_mark_file(const uint8_t *bytes, uint32_t len, od_store_mark_t *out)
{
    return bytes != NULL && len == OD_STORE_MARK_SIZE && od_store_mark_decode(bytes, out);
}

void od_store_mark_log_init(od_store_mark_log_t *log)
{
    memset(log, 0, sizeof *log);
    log->fed = OD_STORE_MARK_PAGE_FIRST;
}

bool od_store_mark_log_page(od_store_mark_log_t *log, uint8_t page,
                            const uint8_t bytes[OD_STORE_MARK_PAGE_SIZE])
{
    od_store_mark_t mark;

    if (page != log->fed || page > OD_STORE_MARK_PAGE_LAST) {
        log->fed = OD_STORE_MARK_PAGE_LAST + 2u;
        return false;
    }
    log->fed = (uint8_t)(page + 1u);
    if (filled(bytes, OD_STORE_MARK_PAGE_SIZE, 0xFFu)) {
        return true;
    }
    log->last_used = page;
    /* A dirty suffix holds no mark, whatever the first bytes say. */
    if (filled(&bytes[OD_STORE_MARK_SIZE], OD_STORE_MARK_PAGE_SIZE - OD_STORE_MARK_SIZE, 0xFFu) &&
        od_store_mark_decode(bytes, &mark)) {
        log->mark = mark;
        log->mark_page = page;
    }
    return true;
}

bool od_store_mark_log_complete(const od_store_mark_log_t *log)
{
    return log->fed == OD_STORE_MARK_PAGE_LAST + 1u;
}

uint8_t od_store_mark_log_next(const od_store_mark_log_t *log)
{
    if (!od_store_mark_log_complete(log)) {
        return 0u;
    }
    const unsigned next = log->last_used == 0u ? OD_STORE_MARK_PAGE_FIRST : log->last_used + 1u;
    return next <= OD_STORE_MARK_PAGE_LAST ? (uint8_t)next : 0u;
}

const od_store_mark_t *od_store_mark_log_current(const od_store_mark_log_t *log)
{
    return od_store_mark_log_complete(log) && log->mark_page != 0u ? &log->mark : NULL;
}

void od_store_mark_log_live(const od_store_mark_log_t *log,
                            const uint8_t device[OD_STORE_MARK_ID_SIZE],
                            const uint8_t medium[OD_STORE_MARK_ID_SIZE], uint32_t bind,
                            od_store_mark_live_t *out)
{
    memcpy(out->medium, medium, OD_STORE_MARK_ID_SIZE);
    out->bind = bind;
    out->nonce = od_store_mark_adopted(od_store_mark_log_current(log), device, medium, bind);
    out->room = od_store_mark_log_next(log) != 0u;
}

bool od_store_mark_page_holds(const uint8_t page[OD_STORE_MARK_PAGE_SIZE],
                              const uint8_t mark[OD_STORE_MARK_SIZE])
{
    od_store_mark_t decoded;
    return memcmp(page, mark, OD_STORE_MARK_SIZE) == 0 &&
           filled(&page[OD_STORE_MARK_SIZE], OD_STORE_MARK_PAGE_SIZE - OD_STORE_MARK_SIZE, 0xFFu) &&
           od_store_mark_decode(page, &decoded);
}

#if OD_STORE_LEGACY_OWNER
void od_store_mark_device(uint8_t out[OD_STORE_MARK_ID_SIZE])
{
    memset(out, 0, OD_STORE_MARK_ID_SIZE);
    od_sec2_app_uid(out);
}
#endif

#if OD_CAP_STORE_ADOPT
bool od_store_mark_new(const uint8_t medium[OD_STORE_MARK_ID_SIZE], uint32_t bind,
                       uint8_t out[OD_STORE_MARK_SIZE], uint64_t *nonce)
{
    od_store_mark_t mark;
    uint8_t random[8];

    memset(&mark, 0, sizeof mark);
    od_store_mark_device(mark.device);
    memcpy(mark.medium, medium, OD_STORE_MARK_ID_SIZE);
    mark.bind = bind;
    if (od_hal_crypto_random(random, sizeof random) != OD_HAL_CRYPTO_OK ||
        filled(random, sizeof random, 0u)) {
        return false;
    }
    mark.nonce = (uint64_t)get32(&random[0]) | ((uint64_t)get32(&random[4]) << 32);
    od_store_mark_encode(&mark, out);
    *nonce = mark.nonce;
    return true;
}
#endif
