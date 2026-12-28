/* Drive the diagnostic adapter below the SDK's void flash calls. */
#include "od_tlsr_layout.h"
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define OD_TLSR_SDK_H
enum {
    FLASH_READ_STATUS_CMD_LOWBYTE = 5,
    MID0113325E = 0x0113325e, MID0114325E = 0x0114325e, MID011460C8 = 0x011460c8,
    MID13325E = 0x13325e, MID134051 = 0x134051, MID136085 = 0x136085,
    MID1360C8 = 0x1360c8, MID1360EB = 0x1360eb, MID14325E = 0x14325e, MID1460C8 = 0x1460c8
};

static int failures;
#define CHECK(x) do { if (!(x)) { ++failures; printf("FAIL %d %s\n", __LINE__, #x); } } while (0)
static uint8_t flash[OD_TLSR_MAC_ADDR + 6];
static unsigned mid = MID136085, busy, reads, mismatch, writes, timeout, drop, torn;
static int no_data, alternate, silent, no_program, stuck, low_supply;
static unsigned protect_bits;
static unsigned blc_flash_mid, unlocks;
static struct { unsigned init_err; } blc_flashProt;

static unsigned flash_read_mid(void)
{
    if (alternate) mid ^= 0x01000000;
    return mid;
}

static unsigned flash_read_status(unsigned cmd)
{
    CHECK(cmd == 5);
    return busy | protect_bits;
}

static void flash_read_data(unsigned addr, unsigned n, uint8_t *buf)
{
    if (no_data) return;
    memcpy(buf, flash + addr, n);
    if (++reads == mismatch) buf[0] ^= 1;
    if (stuck) buf[n - 1] |= 1;
}

static unsigned other_unlocks[2];
static int locked;
typedef uint16_t u16;
typedef u16 (*flash_get_lock_status_t)(void);
static u16 lock_status(void) { return locked ? 0x1c : 0; }
flash_get_lock_status_t flash_get_lock_status_mid = lock_status;
u16 flash_unlock_status;
static void flash_unlock(void) { if (!blc_flashProt.init_err) ++unlocks; }
static int flash_unlock_mid134051(void) { ++other_unlocks[0]; return !locked; }
static int flash_unlock_mid136085(void) { ++other_unlocks[1]; return !locked; }

static void flash_erase_sector(unsigned addr)
{
    CHECK(!busy);
    if (++writes != drop && !silent) memset(flash + addr, 0xff, writes == torn ? 4 : OD_TLSR_SECTOR);
    if (writes == timeout || writes == torn) busy = 1;
}

static void flash_page_program(unsigned addr, unsigned n, uint8_t *data)
{
    CHECK(!busy && addr % OD_TLSR_PAGE + n <= OD_TLSR_PAGE);
    if (++writes == drop || silent || no_program) return;
    if (writes == torn) n /= 2;
    for (unsigned i = 0; i < n; ++i) flash[addr + i] &= data[i];
    if (writes == timeout || writes == torn) busy = 1;
}

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wtype-limits" /* OD_TLSR_WR0_START is zero. */
#include "od_tlsr_flash.c"
#pragma GCC diagnostic pop
#include "od_tlsr_store.c"

bool od_tlsr_flash_supply_ok(void) { return !low_supply; }

static void reset(void)
{
    memset(flash, 0xff, sizeof flash);
    s_blocked = s_reset_blocked = false;
    busy = reads = mismatch = writes = timeout = drop = torn = 0;
}

static uint8_t key[28] = {1}, newer[28] = {2}, got[28], mac[6] = {3};
#define lookup() od_hal_secret_lookup(OD_HAL_SECRET_KEY, got, sizeof got)
#define put(k) od_hal_secret_put(OD_HAL_SECRET_KEY, k, sizeof key)

#include "od_config.h"
#include "od_sec2.h"
#include "od_tlsr_target.h"

static uint8_t uid[16];
static bool unstable;

static void flash_read_uid(unsigned cmd, uint8_t *out)
{
    CHECK(cmd == 0x4b);
    memcpy(out, uid, 16);
    if (unstable) uid[0] ^= 1;
}

static void generateRandomNum(int len, uint8_t *out) { memset(out, 42, len); }

#include "od_tlsr_mac.h"

bool od_tlsr_mac_app_load(uint8_t out[6]) { return od_tlsr_store_mac_read(out); }
void od_tlsr_mac_app_save(const uint8_t in[6]) { (void)od_tlsr_store_mac_write(in); }

static void boot_identity(void)
{
    struct od_sec2_records records;
    reset();
    CHECK(od_tlsr_store_mac_write(mac));
    CHECK(od_tlsr_mac_read(got) && memcmp(got, mac, 6) == 0);
    writes = 0;
    for (int fault = 0; fault < 2; ++fault) {
        unstable = fault == 0;
        mismatch = unstable ? 0 : reads + 1;
        if (!od_tlsr_mac_read(got)) od_tlsr_store_block();
        CHECK(!od_sec2_owner_read(&records));
        CHECK(put(key) == OD_SECRET_IO && writes == 0);
        s_blocked = false;
        CHECK(od_tlsr_store_mac_read(got) && memcmp(got, mac, 6) == 0);
    }
    memset(flash + OD_TLSR_MAC_ADDR, 4, 6);
    CHECK(od_tlsr_mac_read(got) && got[0] == 4);
    uid[0] = 5;
    CHECK(od_tlsr_mac_read(got) && got[0] == 5);
}

static void boot_config(void)
{
    uint8_t blob[3 + 2 + sizeof(struct SecurityConfig) + 2] = {0, 0, 1, 0, 0x27};
    uint8_t work[OD_CONFIG_STORE_HEADER_SIZE + sizeof blob];
    struct SecurityConfig sec = { .flags = OD_SECURITY_FLAG_NO_RESET_PATTERN };

    reset();
    CHECK(!od_tlsr_config_load() && od_hal_secret_idle());
    memcpy(blob + 5, &sec, sizeof sec);
    CHECK(od_config_store_save(work, sizeof work, blob, sizeof blob) == OD_CONFIG_STORE_OK);
    CHECK(od_tlsr_config_load() && od_tlsr_config()->security.flags == sec.flags);
    struct od_sec2_records records;
    struct od_sec2_key_rec owner = { .origin = OD_SEC2_ORIGIN_CLAIMED, .gen = 7, .key = {1} };
    struct od_sec2_state_rec state = { .key_gen = 7, .short_boots = 5 };
    struct od_fr_marker marker = { .stage = OD_FR_STAGE_SCRUB };
    uint8_t encoded[OD_FR_OS2R_LEN];
    od_fr_marker_encode(&marker, encoded);
    od_sec2_os2k_encode(&owner, records.key);
    od_sec2_os2s_encode(&state, records.state);
    CHECK(put(records.key) == OD_SECRET_OK);
    CHECK(od_hal_secret_write(OD_HAL_SECRET_STATE, records.state, sizeof records.state));
    for (unsigned attempt = 0; attempt < 2; ++attempt) {
        s_reset_blocked = false;
        if (attempt) CHECK(od_config_store_save(work, sizeof work, blob, 1) == OD_CONFIG_STORE_OK);
        else mismatch = reads + 1;
        writes = 0;
        CHECK(!od_tlsr_config_load());
        CHECK(!od_hal_secret_write(OD_HAL_SECRET_MARKER, encoded, sizeof encoded) && writes == 0);
        CHECK(od_sec2_owner_read(&records) && records.key_status == OD_SECRET_OK &&
              records.state_status == OD_SECRET_OK);
        CHECK(od_sec2_evaluate(&records, NULL, false, &owner).state == OD_SEC2_CLAIMED);
        CHECK(od_sec2_os2k_decode(records.key, &owner) && owner.gen == 7);
        CHECK(od_sec2_os2s_decode(records.state, &state) && state.short_boots == 5);
        if (!attempt) CHECK(od_tlsr_config_load());
    }
    s_reset_blocked = false;
    CHECK(od_hal_secret_write(OD_HAL_SECRET_MARKER, encoded, sizeof encoded));
    CHECK(!od_tlsr_config_load());
    marker.stage = OD_FR_STAGE_DRAW;
    od_fr_marker_encode(&marker, encoded);
    CHECK(od_hal_secret_write(OD_HAL_SECRET_MARKER, encoded, sizeof encoded));

    reset();
    marker.stage = OD_FR_STAGE_SCRUB;
    od_fr_marker_encode(&marker, encoded);
    blob[4] = 0x7f;
    CHECK(od_config_store_save(work, sizeof work, blob, sizeof blob) == OD_CONFIG_STORE_OK);
    CHECK(od_tlsr_config_load());
    CHECK(!od_hal_secret_write(OD_HAL_SECRET_MARKER, encoded, sizeof encoded));

    reset();
    work[OD_CONFIG_STORE_HEADER_SIZE] ^= 1;
    CHECK(od_hal_nvs_write(work, sizeof work) == OD_HAL_NVS_OK);
    mismatch = reads + 1;
    CHECK(!od_tlsr_config_load());
    CHECK(!od_hal_secret_write(OD_HAL_SECRET_MARKER, encoded, sizeof encoded));
    s_reset_blocked = false;
    CHECK(!od_tlsr_config_load());
    CHECK(put(records.key) == OD_SECRET_OK);
    CHECK(!od_hal_secret_write(OD_HAL_SECRET_MARKER, encoded, sizeof encoded));
    CHECK(od_hal_secret_erase(OD_HAL_SECRET_KEY));
    CHECK(od_hal_secret_write(OD_HAL_SECRET_MARKER, encoded, sizeof encoded));
}

static void evidence(void)
{
    reset();
    blc_flash_mid = mid = 0xffffff;
    CHECK(!od_hal_secret_idle());
    blc_flash_mid = MID0113325E;
    mid = MID13325E;
    alternate = 1;
    CHECK(!od_hal_secret_idle());
    alternate = 0;
    CHECK(!od_tlsr_flash_erase(OD_TLSR_SEC_BANK_A) && !unlocks);
    mid = MID0113325E;
    CHECK(od_hal_secret_idle());
    locked = 1;
    CHECK(!od_tlsr_flash_erase(OD_TLSR_SEC_BANK_A) && unlocks == 1 && !writes);
    locked = 0;
    unlocks = 0;
    blc_flash_mid = mid = MID13325E;
    CHECK(od_hal_secret_idle());
    busy = 1;
    CHECK(!od_tlsr_flash_idle());
    CHECK(put(key) == OD_SECRET_IO && !writes);
    busy = 0;
    no_data = 1;
    CHECK(lookup() == OD_SECRET_IO);
    no_data = 0;
    CHECK(lookup() == OD_SECRET_MISSING);
    CHECK(put(key) == OD_SECRET_OK);
    CHECK(s_sec.len == 99 && lookup() == OD_SECRET_OK && got[0] == 1);
    blc_flashProt.init_err = 1;
    struct od_sec2_records records;
    CHECK(od_sec2_owner_read(&records) && records.key_status == OD_SECRET_OK &&
          !memcmp(records.key, key, sizeof key));
    blc_flashProt.init_err = 0;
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

/* Chips that flash_protection_init() does not know, though the SDK drives them. */
static void other_chips(void)
{
    const unsigned mids[] = { MID136085, MID1360EB, MID011460C8, MID134051 };

    blc_flashProt.init_err = 1;
    for (unsigned i = 0; i < 4; ++i) {
        reset();
        blc_flash_mid = mid = mids[i];
        memset(other_unlocks, 0, sizeof other_unlocks);
        unlocks = 0;
        s_unlocked = false;
        locked = 1;
        CHECK(!od_tlsr_flash_erase(OD_TLSR_SEC_BANK_A) && !writes);
        locked = 0;
        CHECK(put(key) == OD_SECRET_OK && lookup() == OD_SECRET_OK);
        CHECK(!unlocks && other_unlocks[mids[i] != MID134051] == 2 &&
              !other_unlocks[mids[i] == MID134051]);
    }
    blc_flashProt.init_err = 0;
}

/* A chip the SDK has no driver for has to prove that it can be written. */
static void unknown_chip(void)
{
    uint8_t seen[6];

    blc_flashProt.init_err = 1;
    memset(uid, 0xff, sizeof uid);
    unstable = false;
    memset(other_unlocks, 0, sizeof other_unlocks);
    unlocks = 0;
    /* 256 KB wraps addresses: the test sector would be a settings bank. */
    reset();
    s_unlocked = false;
    s_proof = PROVEN;
    blc_flash_mid = mid = 0x126085;
    CHECK(!od_tlsr_flash_idle() && !od_tlsr_flash_unlock());
    CHECK(!od_tlsr_flash_erase(OD_TLSR_STAGE_BASE) && put(key) != OD_SECRET_OK && !writes);

    for (int fault = 0; fault < 7; ++fault) {
        reset();
        blc_flash_mid = mid = 0x146085;
        s_unlocked = false;
        s_proof = PROVEN;
        CHECK(od_tlsr_flash_idle());
        CHECK(lookup() == OD_SECRET_MISSING && !writes);
        if (fault == 0) {
            /* Leftovers of another image, and what lies around the test sector. */
            memset(flash + OD_TLSR_PROBE_SECTOR - 1, 0x5a, OD_TLSR_SECTOR + 2);
            low_supply = 1;
            CHECK(!od_tlsr_flash_unlock() && !writes);
            low_supply = 0;
            CHECK(od_tlsr_flash_unlock() && writes == 2);
            CHECK(flash[OD_TLSR_PROBE_SECTOR - 1] == 0x5a &&
                  flash[OD_TLSR_PROBE_SECTOR + OD_TLSR_SECTOR] == 0x5a);
            CHECK(od_tlsr_flash_unlock() && writes == 2);
            CHECK(put(key) == OD_SECRET_OK && lookup() == OD_SECRET_OK && got[0] == 1);
            CHECK(od_tlsr_flash_erase(OD_TLSR_STAGE_BASE));
            /* No unique ID: the random address is kept, so the next boot has it too. */
            CHECK(od_tlsr_mac_read(got));
            memcpy(seen, got, 6);
            CHECK(od_tlsr_store_mac_read(got) && !memcmp(got, seen, 6));
            continue;
        }
        /* Zeros an interrupted boot left must not pass for programmed ones. */
        if (fault >= 5) memset(flash + OD_TLSR_PROBE_SECTOR, 0, OD_TLSR_SECTOR);
        if (fault == 6) {
            CHECK(od_tlsr_flash_unlock() && writes == 2 && put(key) == OD_SECRET_OK);
            continue;
        }
        no_program = fault == 5;
        protect_bits = fault == 1 ? 0x04 : 0;
        silent = fault == 2;
        stuck = fault == 3;
        timeout = fault == 4;
        CHECK(!od_tlsr_flash_unlock());
        unsigned tries = writes;
        CHECK(tries <= 2 && (fault != 1 || !tries));
        CHECK(!od_tlsr_flash_erase(OD_TLSR_STAGE_BASE) && put(key) != OD_SECRET_OK);
        busy = 0;
        CHECK(!od_tlsr_flash_unlock() && writes == tries);
        protect_bits = silent = no_program = stuck = timeout = 0;
    }
    /* Each block-protect bit, BP0 to BP3, refuses on its own. */
    for (protect_bits = 0x04; protect_bits <= 0x20; protect_bits <<= 1) {
        reset();
        s_unlocked = false;
        s_proof = PROVEN;
        CHECK(!od_tlsr_flash_unlock() && !writes);
    }
    protect_bits = 0;

    /* A record header cut in its last program is finished before the config is loaded, when the
     * supply is not measured yet: that must not run the write test. */
    reset();
    CHECK(put(key) == OD_SECRET_OK);
    flash[OD_TLSR_SEC_BANK_A] |= 0x80;
    s_unlocked = false;
    s_proof = PROVEN;
    memset(flash + OD_TLSR_PROBE_SECTOR, 0x5a, 4);
    writes = 0;
    CHECK(lookup() == OD_SECRET_OK && got[0] == 1 && writes == 1);
    CHECK(flash[OD_TLSR_PROBE_SECTOR] == 0x5a && s_proof == UNKNOWN);
    CHECK(od_tlsr_flash_unlock() && writes == 3);

    CHECK(!unlocks && !other_unlocks[0] && !other_unlocks[1]);
    blc_flashProt.init_err = 0;
    blc_flash_mid = mid = MID13325E;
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
        /* A cut magic program is finished on the next read; earlier cuts keep the old record. */
        CHECK(lookup() == OD_SECRET_OK && got[0] == (step == 5 ? 1 : 2));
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
    boot_identity();
    boot_config();
    historic();
    other_chips();
    unknown_chip();
    publication();
    siblings();
    return failures != 0;
}
