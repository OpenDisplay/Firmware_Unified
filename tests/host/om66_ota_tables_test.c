/* om66_ota_tables_test.c -- a tag takes the next update whatever an interrupted one left in its two
 * boot tables (targets/onmicro-om6626/src/ota/update.c). */
#include "../../targets/onmicro-om6626/src/ota/update.c"

#include "od_check.h"

enum { SIZE = 4096 };

const uint8_t target_id[32] = "SlideTag";
const uint32_t revision = 7u;

static uint8_t flash[1u << 20];
static unsigned writes, refuse_from;

void fetch(uint32_t addr, void *p, unsigned n) { memcpy(p, flash + addr, n); }

bool erase_sector(uint32_t addr)
{
    if (writes++ >= refuse_from) {
        return false;
    }
    memset(flash + addr, 0xFF, SECTOR);
    return true;
}

bool program(uint32_t addr, const uint8_t *p, unsigned n)
{
    if (writes++ >= refuse_from) {
        return false;
    }
    for (unsigned i = 0; i < n; i++) {
        flash[addr + i] &= p[i];
    }
    return true;
}

bool geometry(void) { return true; }
bool mapping_ok(void) { return true; }
const uint8_t *mapped(void) { return flash + LOW; }

/* Unused here: resuming a transfer. */
uint32_t od_config_store_crc32_update(uint32_t crc, const uint8_t *data, uint32_t len)
{
    (void)data;
    (void)len;
    return crc;
}

static void put_table(uint32_t sector, bool valid)
{
    uint8_t *t = flash + sector;

    memset(t, 0, 512u);
    t[PART + 4u] = 0x60u;
    put(t + PART + 8u, LOW / SECTOR);
    put(t + PART + 12u, SIZE);
    if (valid) {
        t[SIG] = 0x55u;
        t[SIG + 1u] = 0xAAu;
    }
}

static void installed(bool primary, bool backup)
{
    uint8_t *app = flash + LOW;

    memset(flash, 0xFF, sizeof flash);
    put(app, 0x20012000u);
    put(app + 4u, LINK + 0x101u);
    put(app + 36u, LINK);
    put(app + 40u, 0x46533252u);
    put(app + 52u, 0x6626A100u);
    memcpy(app + SIZE - TRSIZE, "SDG1", 4u);
    put(app + SIZE - TRSIZE + 4u, revision);
    memcpy(app + SIZE - TRSIZE + 8u, target_id, sizeof target_id);
    put_table(0x1000u, primary);
    put_table(0x2000u, backup);
    writes = 0u;
    refuse_from = UINT32_MAX;
}

static bool published(void)
{
    return publish(&boot, SIZE, 0x1234u);
}

int main(void)
{
    const uint8_t mark[2] = { 0x55u, 0xAAu };
    unsigned all;

    CASE("a tag as it is after an update");
    installed(true, false);
    CHECK(validate_start() && boot.mbr == 0x1000u && unchanged());
    CHECK(published() && signature(0x1000u) && !signature(0x2000u));
    CHECK(le(flash + 0x1000u + PART + 8u) == HIGH / SECTOR);
    all = writes;

    CASE("both tables signed: sector 1 counts, as in the ROM");
    installed(true, true);
    CHECK(validate_start() && boot.mbr == 0x1000u && unchanged());
    CHECK(published() && signature(0x1000u) && !signature(0x2000u));

    CASE("only the backup signed");
    installed(false, true);
    CHECK(validate_start() && boot.mbr == 0x2000u && unchanged());
    memcpy(flash + 0x1000u + SIG, mark, sizeof mark);
    CHECK(!unchanged());

    CASE("no table signed");
    installed(false, false);
    CHECK(!validate_start());

    CASE("a staged image that carries the marker bytes");
    installed(true, false);
    memcpy(flash + 0x80000u + SIG, mark, sizeof mark);
    memcpy(flash + 0x81000u + SIG, mark, sizeof mark);
    CHECK(validate_start());

    CASE("the update is committed once sector 1 is written");
    installed(true, false);
    CHECK(validate_start());
    refuse_from = all - 1u;
    CHECK(published() && signature(0x1000u) && signature(0x2000u));
    installed(true, false);
    CHECK(validate_start());
    refuse_from = all - 2u;
    CHECK(!published() && !signature(0x1000u) && signature(0x2000u));
    return OD_CHECK_REPORT("om66_ota_tables");
}
