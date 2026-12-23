/* A simulated OM6626 internal flash behind od_om66_flash.h, for the store tests.
 *
 * NOR semantics: erase sets a 4 KB sector to 0xFF, program can only clear bits (new = old & data).
 * The write guard is the target's own: od_om66_flash_writable is inline in od_om66_flash.h.
 *
 * Power cuts: fake_flash_cut_after(n) lets n erase/program operations complete and interrupts
 * the next one part-way -- an erase leaves the first half of the sector erased and the rest as it
 * was, a program lands only its first half -- and then longjmps to the test's restart point. */
#include "fake_om66_flash.h"

#include "od_om66_flash.h"
#include "od_om66_layout.h"

#include <string.h>

uint8_t fake_flash[FAKE_FLASH_SIZE];
static long s_budget = -1;
static jmp_buf *s_cut;
unsigned long fake_flash_ops;

void fake_flash_reset(void)
{
    memset(fake_flash, 0xFF, sizeof fake_flash);
    s_budget = -1;
    s_cut = NULL;
    fake_flash_ops = 0u;
    fake_flash_supply_low = false;
}

void fake_flash_cut_after(long n, jmp_buf *where)
{
    s_budget = n;
    s_cut = where;
}

void fake_flash_no_cut(void)
{
    s_budget = -1;
    s_cut = NULL;
}

static bool cut_now(void)
{
    fake_flash_ops++;
    if (s_budget < 0) {
        return false;
    }
    if (s_budget == 0) {
        return true;
    }
    s_budget--;
    return false;
}

bool od_om66_flash_erase(uint32_t addr)
{
    if ((addr & (OD_OM66_SECTOR - 1u)) != 0u || !od_om66_flash_writable(addr, OD_OM66_SECTOR)) {
        return false;
    }
    if (cut_now()) {
        memset(&fake_flash[addr], 0xFF, OD_OM66_SECTOR / 2u);
        longjmp(*s_cut, 1);
    }
    memset(&fake_flash[addr], 0xFF, OD_OM66_SECTOR);
    return true;
}

bool od_om66_flash_program(uint32_t addr, const uint8_t *data, uint32_t len)
{
    uint32_t i, n = len;

    if (data == NULL || !od_om66_flash_writable(addr, len)) {
        return false;
    }
    if (cut_now()) {
        n = len / 2u;
    }
    for (i = 0u; i < n; ++i) {
        fake_flash[addr + i] &= data[i];
    }
    if (n != len) {
        longjmp(*s_cut, 1);
    }
    return true;
}

void od_om66_flash_read(uint32_t addr, uint8_t *buf, uint32_t len)
{
    memcpy(buf, &fake_flash[addr], len);
}

bool fake_flash_supply_low;

bool od_om66_flash_supply_ok(void)
{
    return !fake_flash_supply_low;
}
