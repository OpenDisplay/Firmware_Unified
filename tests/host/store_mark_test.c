/* store_mark: the 64-byte ownership mark of protocol 13.5 against the canonical vectors
 * (opendisplay-protocol tests/vectors/store_vectors.json, "ownership_marks"), its validity rules,
 * the adoption test and the raw page log's page selection. */
#include "od_check.h"
#include "od_config_store.h"
#include "od_hal_crypto.h"
#include "od_sec2_app.h"
#include "od_store_mark.h"

#include <string.h>

static const uint8_t DEVICE[16] = { 0x49, 0xA4, 0xC1, 0x38, 0x12, 0x34, 0x56, 0x00 };

static const uint8_t RAW_MEDIUM[16] = { 0xE4, 0x60, 0x0B, 0x00, 0x01, 0x02, 0x03, 0x04,
                                        0x05, 0x06, 0x07, 0x08, 0x85, 0x60, 0x15, 0x00 };
static const uint8_t RAW_PREFIX[32] = { 0x49, 0x44, 0x49, 0x53, 0x02, 0xF0, 0x00, 0x00,
                                        0x00, 0x10, 0x00, 0x00, 0x44, 0x33, 0x22, 0x11 };
static const uint32_t RAW_START = 917504u;
static const uint32_t RAW_LENGTH = 1048576u;
static const uint32_t RAW_BIND = 2283135842u;
static const uint8_t RAW_NONCE[8] = { 0x5A, 0x1B, 0x2C, 0x3D, 0x4E, 0x5F, 0x60, 0x71 };
static const uint8_t RAW_ADOPTED[64] = {
    0x4F, 0x44, 0x4F, 0x57, 0x01, 0x01, 0x00, 0x00, 0x49, 0xA4, 0xC1, 0x38, 0x12, 0x34, 0x56, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x5A, 0x1B, 0x2C, 0x3D, 0x4E, 0x5F, 0x60, 0x71,
    0xE4, 0x60, 0x0B, 0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x85, 0x60, 0x15, 0x00,
    0x62, 0xE3, 0x15, 0x88, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0E, 0xCD, 0xFB, 0x7D,
};

static const uint8_t SD_MEDIUM[16] = { 0x03, 0x53, 0x44, 0x53, 0x44, 0x33, 0x32, 0x47,
                                       0x80, 0x12, 0x34, 0x56, 0x78, 0x01, 0x4A, 0xF1 };
static const uint64_t SD_CAPACITY = 31914983424u;
static const uint32_t SD_SERIAL = 305441741u;
static const uint32_t SD_BIND = 1900401905u;
static const uint8_t SD_NONCE[8] = { 0x81, 0x92, 0xA3, 0xB4, 0xC5, 0xD6, 0xE7, 0xF8 };
static const uint8_t SD_ADOPTED[64] = {
    0x4F, 0x44, 0x4F, 0x57, 0x01, 0x01, 0x00, 0x00, 0x49, 0xA4, 0xC1, 0x38, 0x12, 0x34, 0x56, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x81, 0x92, 0xA3, 0xB4, 0xC5, 0xD6, 0xE7, 0xF8,
    0x03, 0x53, 0x44, 0x53, 0x44, 0x33, 0x32, 0x47, 0x80, 0x12, 0x34, 0x56, 0x78, 0x01, 0x4A, 0xF1,
    0xF1, 0xD4, 0x45, 0x71, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xB2, 0x5E, 0x01, 0xCE,
};

static uint8_t g_random[8];
static bool g_random_fails;

void od_sec2_app_uid(uint8_t uid[8])
{
    memcpy(uid, DEVICE, 8u);
}

enum od_hal_crypto_status od_hal_crypto_random(uint8_t *buf, uint16_t len)
{
    if (g_random_fails) {
        return OD_HAL_CRYPTO_ERROR;
    }
    memset(buf, 0, len);
    memcpy(buf, g_random, len < sizeof g_random ? len : sizeof g_random);
    return OD_HAL_CRYPTO_OK;
}

static uint64_t le64(const uint8_t b[8])
{
    uint64_t v = 0u;
    for (unsigned i = 8u; i-- > 0u;) {
        v = (v << 8) | b[i];
    }
    return v;
}

static void put_crc(uint8_t mark[64])
{
    const uint32_t crc = od_config_store_crc32(mark, 60u);
    for (unsigned i = 0u; i < 4u; i++) {
        mark[60u + i] = (uint8_t)(crc >> (8u * i));
    }
}

static void test_vectors(void)
{
    od_store_mark_t mark;
    uint8_t out[64];
    uint8_t device[16];
    uint64_t nonce = 0u;

    CASE("bind of the vector layout keys");
    CHECK(od_store_mark_bind_raw(RAW_PREFIX, RAW_START, RAW_LENGTH) == RAW_BIND);
    CHECK(od_store_mark_bind_sd(SD_CAPACITY, SD_SERIAL) == SD_BIND);

    CASE("device identity: the SEC2 uid, zero padded");
    od_store_mark_device(device);
    CHECK(memcmp(device, DEVICE, sizeof device) == 0);

    CASE("raw vector encodes and decodes");
    memset(&mark, 0, sizeof mark);
    memcpy(mark.device, DEVICE, 16u);
    memcpy(mark.medium, RAW_MEDIUM, 16u);
    mark.nonce = le64(RAW_NONCE);
    mark.bind = RAW_BIND;
    od_store_mark_encode(&mark, out);
    CHECK(memcmp(out, RAW_ADOPTED, 64u) == 0);
    memset(&mark, 0, sizeof mark);
    CHECK(od_store_mark_decode(RAW_ADOPTED, &mark));
    CHECK(mark.nonce == le64(RAW_NONCE) && mark.bind == RAW_BIND);
    CHECK(memcmp(mark.medium, RAW_MEDIUM, 16u) == 0 && memcmp(mark.device, DEVICE, 16u) == 0);
    CHECK(od_store_mark_adopted(&mark, DEVICE, RAW_MEDIUM, RAW_BIND) == le64(RAW_NONCE));

    CASE("sd vector encodes and decodes as a mark file");
    memcpy(mark.medium, SD_MEDIUM, 16u);
    mark.nonce = le64(SD_NONCE);
    mark.bind = SD_BIND;
    od_store_mark_encode(&mark, out);
    CHECK(memcmp(out, SD_ADOPTED, 64u) == 0);
    CHECK(od_store_mark_file(SD_ADOPTED, 64u, &mark));
    CHECK(od_store_mark_adopted(&mark, DEVICE, SD_MEDIUM, SD_BIND) == le64(SD_NONCE));

    CASE("a new mark takes its nonce from the random source");
    memcpy(g_random, RAW_NONCE, 8u);
    CHECK(od_store_mark_new(RAW_MEDIUM, RAW_BIND, out, &nonce));
    CHECK(nonce == le64(RAW_NONCE) && memcmp(out, RAW_ADOPTED, 64u) == 0);
    memset(g_random, 0, sizeof g_random);
    CHECK(!od_store_mark_new(RAW_MEDIUM, RAW_BIND, out, &nonce));
    g_random_fails = true;
    memcpy(g_random, RAW_NONCE, 8u);
    CHECK(!od_store_mark_new(RAW_MEDIUM, RAW_BIND, out, &nonce));
    g_random_fails = false;
}

static void test_validity(void)
{
    od_store_mark_t mark;
    uint8_t bad[64];

    CASE("any changed byte breaks the CRC");
    for (unsigned i = 0u; i < 64u; i++) {
        memcpy(bad, RAW_ADOPTED, 64u);
        bad[i] ^= 0x01u;
        CHECK(!od_store_mark_decode(bad, &mark));
    }

    CASE("magic, version, kind, reserved bytes and zero nonce are checked under a good CRC");
    static const unsigned fields[] = { 0u, 3u, 4u, 5u, 6u, 7u, 52u, 55u, 59u };
    for (unsigned i = 0u; i < sizeof fields / sizeof fields[0]; i++) {
        memcpy(bad, RAW_ADOPTED, 64u);
        bad[fields[i]] ^= 0x02u;
        put_crc(bad);
        CHECK(!od_store_mark_decode(bad, &mark));
    }
    memcpy(bad, RAW_ADOPTED, 64u);
    memset(&bad[24], 0, 8u);
    put_crc(bad);
    CHECK(!od_store_mark_decode(bad, &mark));
    memcpy(bad, RAW_ADOPTED, 64u);
    put_crc(bad);
    CHECK(od_store_mark_decode(bad, &mark));

    CASE("a mark file is exactly one mark long");
    CHECK(!od_store_mark_file(SD_ADOPTED, 63u, &mark));
    CHECK(!od_store_mark_file(SD_ADOPTED, 65u, &mark));
    CHECK(!od_store_mark_file(NULL, 64u, &mark));

    CASE("another device, medium or layout reads unadopted");
    uint8_t other[16];
    CHECK(od_store_mark_decode(RAW_ADOPTED, &mark));
    memcpy(other, DEVICE, 16u);
    other[15] = 1u;
    CHECK(od_store_mark_adopted(&mark, other, RAW_MEDIUM, RAW_BIND) == 0u);
    memcpy(other, RAW_MEDIUM, 16u);
    other[3] ^= 1u;
    CHECK(od_store_mark_adopted(&mark, DEVICE, other, RAW_BIND) == 0u);
    CHECK(od_store_mark_adopted(&mark, DEVICE, RAW_MEDIUM,
                                od_store_mark_bind_raw(RAW_PREFIX, RAW_START + 4096u, RAW_LENGTH)) == 0u);
    CHECK(od_store_mark_adopted(NULL, DEVICE, RAW_MEDIUM, RAW_BIND) == 0u);
}

static uint8_t g_pages[16][256];

static void erase_pages(void)
{
    memset(g_pages, 0xFF, sizeof g_pages);
}

static void put_mark(uint8_t page, const uint8_t mark[64])
{
    memcpy(g_pages[page], mark, 64u);
}

static bool feed(od_store_mark_log_t *log)
{
    od_store_mark_log_init(log);
    for (uint8_t i = OD_STORE_MARK_PAGE_FIRST; i <= OD_STORE_MARK_PAGE_LAST; i++) {
        if (!od_store_mark_log_page(log, i, g_pages[i])) {
            return false;
        }
    }
    return od_store_mark_log_complete(log);
}

static void test_page_log(void)
{
    od_store_mark_log_t log;
    od_store_mark_live_t live;
    uint8_t second[64];
    od_store_mark_t mark;

    CHECK(od_store_mark_decode(RAW_ADOPTED, &mark));
    mark.nonce = 0x0102030405060708u;
    od_store_mark_encode(&mark, second);

    CASE("an erased sector: no mark, ADOPT uses page 1");
    erase_pages();
    CHECK(feed(&log));
    CHECK(od_store_mark_log_current(&log) == NULL && od_store_mark_log_next(&log) == 1u);
    od_store_mark_log_live(&log, DEVICE, RAW_MEDIUM, RAW_BIND, &live);
    CHECK(live.nonce == 0u && live.room && live.bind == RAW_BIND);

    CASE("one mark in page 1 is current; ADOPT moves on to page 2");
    put_mark(1u, RAW_ADOPTED);
    CHECK(feed(&log));
    CHECK(od_store_mark_log_current(&log) != NULL && od_store_mark_log_next(&log) == 2u);
    od_store_mark_log_live(&log, DEVICE, RAW_MEDIUM, RAW_BIND, &live);
    CHECK(live.nonce == le64(RAW_NONCE));
    od_store_mark_log_live(&log, DEVICE, RAW_MEDIUM, RAW_BIND + 1u, &live);
    CHECK(live.nonce == 0u);

    CASE("the highest page holding a mark is current");
    put_mark(4u, second);
    CHECK(feed(&log));
    od_store_mark_log_live(&log, DEVICE, RAW_MEDIUM, RAW_BIND, &live);
    CHECK(live.nonce == 0x0102030405060708u && od_store_mark_log_next(&log) == 5u);

    CASE("a torn page above it holds none but uses its page");
    memcpy(g_pages[6], second, 20u);
    CHECK(feed(&log));
    od_store_mark_log_live(&log, DEVICE, RAW_MEDIUM, RAW_BIND, &live);
    CHECK(live.nonce == 0x0102030405060708u && od_store_mark_log_next(&log) == 7u);

    CASE("a dirty suffix holds no mark");
    put_mark(7u, RAW_ADOPTED);
    g_pages[7][200] = 0x00u;
    CHECK(feed(&log));
    od_store_mark_log_live(&log, DEVICE, RAW_MEDIUM, RAW_BIND, &live);
    CHECK(live.nonce == 0x0102030405060708u && od_store_mark_log_next(&log) == 8u);
    CHECK(!od_store_mark_page_holds(g_pages[7], RAW_ADOPTED));
    CHECK(od_store_mark_page_holds(g_pages[1], RAW_ADOPTED));
    CHECK(!od_store_mark_page_holds(g_pages[1], second));

    CASE("a current mark naming another device reads unadopted, whatever lies below");
    {
        uint8_t foreign[64];
        od_store_mark_t other = mark;
        other.device[0] ^= 0xFFu;
        od_store_mark_encode(&other, foreign);
        put_mark(9u, foreign);
    }
    CHECK(feed(&log));
    od_store_mark_log_live(&log, DEVICE, RAW_MEDIUM, RAW_BIND, &live);
    CHECK(live.nonce == 0u && live.room && od_store_mark_log_next(&log) == 10u);

    CASE("page 15 not erased leaves no room");
    g_pages[15][255] = 0xFEu;
    CHECK(feed(&log));
    od_store_mark_log_live(&log, DEVICE, RAW_MEDIUM, RAW_BIND, &live);
    CHECK(!live.room && od_store_mark_log_next(&log) == 0u);
    erase_pages();
    put_mark(15u, RAW_ADOPTED);
    CHECK(feed(&log));
    od_store_mark_log_live(&log, DEVICE, RAW_MEDIUM, RAW_BIND, &live);
    CHECK(live.nonce == le64(RAW_NONCE) && !live.room);

    CASE("pages are fed in order, once");
    erase_pages();
    od_store_mark_log_init(&log);
    CHECK(!od_store_mark_log_page(&log, 2u, g_pages[2]));
    CHECK(od_store_mark_log_next(&log) == 0u && od_store_mark_log_current(&log) == NULL);
    od_store_mark_log_init(&log);
    CHECK(!od_store_mark_log_page(&log, 0u, g_pages[0]));
    od_store_mark_log_init(&log);
    CHECK(od_store_mark_log_page(&log, 1u, g_pages[1]));
    CHECK(!od_store_mark_log_complete(&log) && od_store_mark_log_next(&log) == 0u);
}

int main(void)
{
    test_vectors();
    test_validity();
    test_page_log();
    return OD_CHECK_REPORT("store_mark");
}
