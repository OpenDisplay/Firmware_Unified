/* Drive the diagnostic adapter below the SDK's void flash calls. */
#include "od_tlsr_layout.h"
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define OD_TLSR_SDK_H
enum {
    FLASH_READ_STATUS_CMD_LOWBYTE = 5,
    MID13325E = 0x13325e, MID134051 = 0x134051, MID136085 = 0x136085,
    MID1360C8 = 0x1360c8, MID1360EB = 0x1360eb, MID14325E = 0x14325e, MID1460C8 = 0x1460c8
};

static int failures;
#define CHECK(x) do { if (!(x)) { ++failures; printf("FAIL %d %s\n", __LINE__, #x); } } while (0)
static uint8_t flash[OD_TLSR_WR1_END];
static unsigned mid = MID136085, busy, reads, mismatch, writes, timeout, drop, torn;
static int no_data, alternate;

static unsigned flash_read_raw_mid(void)
{
    if (alternate) mid = mid == MID136085 ? MID1360EB : MID136085;
    return mid;
}

static unsigned flash_read_status(unsigned cmd)
{
    CHECK(cmd == 5);
    return busy;
}

static void flash_read_data(unsigned addr, unsigned n, uint8_t *buf)
{
    if (no_data) return;
    memcpy(buf, flash + addr, n);
    if (++reads == mismatch) buf[0] ^= 1;
}

static void flash_unlock(void) {}

static void flash_erase_sector(unsigned addr)
{
    CHECK(!busy);
    if (++writes != drop) memset(flash + addr, 0xff, writes == torn ? 4 : OD_TLSR_SECTOR);
    if (writes == timeout || writes == torn) busy = 1;
}

static void flash_page_program(unsigned addr, unsigned n, uint8_t *data)
{
    CHECK(!busy && addr % OD_TLSR_PAGE + n <= OD_TLSR_PAGE);
    if (++writes == drop) return;
    if (writes == torn) n /= 2;
    for (unsigned i = 0; i < n; ++i) flash[addr + i] &= data[i];
    if (writes == timeout || writes == torn) busy = 1;
}

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wtype-limits" /* OD_TLSR_WR0_START is zero. */
#include "od_tlsr_flash.c"
#pragma GCC diagnostic pop
#include "od_tlsr_store.c"

bool od_tlsr_flash_supply_ok(void) { return true; }

static void reset(void)
{
    memset(flash, 0xff, sizeof flash);
    s_blocked = false;
    busy = reads = mismatch = writes = timeout = drop = torn = 0;
}

static uint8_t key[28] = {1}, newer[28] = {2}, got[28], mac[6] = {3};
#define lookup() od_hal_secret_lookup(OD_HAL_SECRET_KEY, got, sizeof got)
#define put(k) od_hal_secret_put(OD_HAL_SECRET_KEY, k, sizeof key)

static void evidence(void)
{
    reset();
    mid = 0xffffff;
    CHECK(!od_hal_secret_idle());
    alternate = 1;
    CHECK(!od_hal_secret_idle());
    alternate = 0;
    mid = MID136085;
    CHECK(od_hal_secret_idle());
    mid = MID1360EB;
    CHECK(!od_hal_secret_idle());
    mid = MID136085;
    busy = 1;
    CHECK(put(key) == OD_SECRET_IO && !writes);
    busy = 0;
    no_data = 1;
    CHECK(lookup() == OD_SECRET_IO);
    no_data = 0;
    CHECK(lookup() == OD_SECRET_MISSING);
    CHECK(put(key) == OD_SECRET_OK);
    CHECK(s_sec.len == 99 && lookup() == OD_SECRET_OK && got[0] == 1);
    struct od_tlsr_store stale = s_sec;
    CHECK(put(newer) == OD_SECRET_OK);
    s_sec = stale;
    reads = 0;
    CHECK(lookup() == OD_SECRET_OK && got[0] == 2);
    unsigned count = reads;
    for (mismatch = 1; mismatch <= count; ++mismatch) {
        reads = 0;
        CHECK(lookup() == OD_SECRET_IO);
    }
    mismatch = 0;
    writes = 0;
    flash[OD_TLSR_SEC_BANK_B + 16] ^= 1;
    CHECK(lookup() == OD_SECRET_IO);
    CHECK(put(key) == OD_SECRET_IO);
    CHECK(!od_hal_secret_write(OD_HAL_SECRET_STATE, key, 16));
    CHECK(!od_hal_secret_write(OD_HAL_SECRET_MARKER, key, 12));
    CHECK(!od_hal_secret_erase(OD_HAL_SECRET_KEY));
    CHECK(!od_tlsr_store_mac_write(mac));
    CHECK(od_tlsr_store_purge_all() != 0 && !writes);
}

/* Legacy ODS1 records have a single header program and no MAC slot. */
static void historic(void)
{
    uint8_t *bank = flash + OD_TLSR_SEC_BANK_A;
    reset();
    memcpy(bank, "ODS1", 4);
    wr32(bank + 4, 41);
    wr32(bank + 8, 99);
    memset(bank + 16, 0, 99);
    bank[16] = sizeof key;
    memcpy(bank + 17, key, sizeof key);
    uint32_t crc = od_config_store_crc32_update(0, bank + 4, 8);
    wr32(bank + 12, od_config_store_crc32_update(crc, bank + 16, 99));
    CHECK(lookup() == OD_SECRET_OK && got[0] == 1);
    memcpy(flash + OD_TLSR_SEC_BANK_B, bank, 115);
    CHECK(lookup() == OD_SECRET_IO);
    memset(flash + OD_TLSR_SEC_BANK_B + 4, 0xff, 12);
    CHECK(lookup() == OD_SECRET_IO && put(newer) == OD_SECRET_IO && !writes);
    memset(flash + OD_TLSR_SEC_BANK_B, 0xff, 4);
    CHECK(lookup() == OD_SECRET_OK && got[0] == 1);
    CHECK(put(newer) == OD_SECRET_OK && s_sec.seq == 42);
}

static void publication(void)
{
    /* Erase, two payload chunks, metadata, magic. */
    for (unsigned step = 1; step <= 5; ++step) {
        reset();
        CHECK(put(key) == OD_SECRET_OK);
        CHECK(put(newer) == OD_SECRET_OK);
        writes = 0;
        torn = step;
        CHECK(put(key) == OD_SECRET_UNCERTAIN);
        CHECK(!od_hal_secret_idle() && writes == step);
        busy = 0;
        if (step == 5) {
            CHECK(lookup() == OD_SECRET_IO);
        } else {
            CHECK(lookup() == OD_SECRET_OK && got[0] == 2);
        }
        reset();
        CHECK(put(key) == OD_SECRET_OK);
        writes = 0;
        drop = step;
        flash[OD_TLSR_SEC_BANK_B + 300] = 0;
        CHECK(put(newer) == OD_SECRET_UNCERTAIN);
        CHECK(writes == step && rd32(flash + OD_TLSR_SEC_BANK_B) == UINT32_MAX);
        CHECK(lookup() == OD_SECRET_OK && got[0] == 1);
    }
    reset();
    timeout = 5;
    CHECK(put(key) == OD_SECRET_UNCERTAIN);
    CHECK(!od_hal_secret_idle() && lookup() == OD_SECRET_IO);
    busy = 0;
    CHECK(lookup() == OD_SECRET_OK && got[0] == 1);
}

static void siblings(void)
{
    uint32_t len;
    reset();
    drop = 2;
    CHECK(!od_tlsr_store_mac_write(mac));
    CHECK(!od_hal_secret_idle() && put(key) == OD_SECRET_IO);
    reset();
    CHECK(od_hal_nvs_size(&len) == OD_HAL_NVS_ENOENT);
    CHECK(od_hal_nvs_write(key, sizeof key) == OD_HAL_NVS_OK);
    CHECK(od_hal_nvs_write(newer, sizeof newer) == OD_HAL_NVS_OK);
    writes = 0;
    flash[OD_TLSR_CFG_BANK_B + 12] ^= 1;
    CHECK(od_hal_nvs_size(&len) == OD_HAL_NVS_EIO && !len);
    CHECK(od_hal_nvs_read(0, got, sizeof got) == OD_HAL_NVS_EIO);
    CHECK(od_hal_nvs_erase() == OD_HAL_NVS_EIO);
    CHECK(od_tlsr_store_purge_all() != 0 && !writes);

    reset();
    CHECK(put(key) == OD_SECRET_OK);
    CHECK(od_tlsr_store_mac_write(mac));
    CHECK(!od_tlsr_store_mac_write(newer));
    CHECK(!od_hal_secret_idle());
    s_blocked = false;
    CHECK(od_hal_secret_write(OD_HAL_SECRET_MARKER, key, 12));
    CHECK(od_hal_secret_write(OD_HAL_SECRET_STATE, newer, 16));
    CHECK(od_hal_secret_erase(OD_HAL_SECRET_KEY));
    CHECK(od_tlsr_store_purge_all() == 0);
    CHECK(lookup() == OD_SECRET_MISSING);
    CHECK(od_hal_secret_read(OD_HAL_SECRET_MARKER, got, 12) && got[0] == 1);
    CHECK(od_hal_secret_read(OD_HAL_SECRET_STATE, got, 16) && got[0] == 2);
    CHECK(od_tlsr_store_mac_read(got) && got[0] == 3);
    writes = 0;
    mismatch = reads + 1;
    CHECK(!od_hal_secret_read(OD_HAL_SECRET_MARKER, got, 12));
    CHECK(!od_hal_secret_idle() && !od_hal_secret_erase(OD_HAL_SECRET_STATE) && !writes);
}

int main(void)
{
    evidence();
    historic();
    publication();
    siblings();
    return failures != 0;
}
