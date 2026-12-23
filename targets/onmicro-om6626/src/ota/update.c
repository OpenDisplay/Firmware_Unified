#include "update.h"
#include "ota12.h"

#include "od_config_store.h"

static uint8_t scratch[256] __attribute__((aligned(4)));
static uint8_t table[512] __attribute__((aligned(4)));

static uint16_t crc16(uint16_t c, const uint8_t *p, unsigned n) {
    while (n--) {
        c ^= (uint16_t)*p++ << 8;
        for (unsigned b = 0; b < 8; b++)
            c = (uint16_t)((c << 1) ^ ((c & 0x8000) ? 0x1021 : 0));
    }
    return c;
}

static bool vectors(const uint8_t *p, uint32_t len) {
    uint32_t sp = le(p), reset = le(p + 4);
    return sp > 0x20000000 && sp <= 0x20013ea0 && !(sp & 3) && (reset & 1) && reset >= LINK + 64 &&
           reset < LINK + len - TRSIZE && le(p + 36) == LINK && le(p + 40) == 0x46533252 &&
           le(p + 52) == 0x6626a100;
}
static bool trailer(uint32_t base, uint32_t len, uint32_t *ver) {
    fetch(base + len - TRSIZE, scratch, TRSIZE);
    *ver = le(scratch + 4);
    return !memcmp(scratch, "SDG1", 4) && !memcmp(scratch + 8, target_id, 32);
}

static bool signature(uint32_t sector) {
    fetch(sector + SIG, scratch, 2);
    return scratch[0] == 0x55 && scratch[1] == 0xaa;
}
// No other partition record (in table) may overlap [start, start + len).
static bool records_clear(uint32_t start, uint32_t len) {
    for (unsigned i = 1; i < 8; i++) {
        const uint8_t *q = table + PART + i * 16;
        uint32_t page = le(q + 8), n = le(q + 12);
        if (!n || (n == UINT32_MAX && page == UINT32_MAX))
            continue;
        if (page >= 256 || n > 0x100000 - (page << 12))
            return false;
        uint32_t a = page << 12;
        if (a < start + len && a + n > start)
            return false;
    }
    return true;
}
static struct report boot;
struct progress progress;
static SHA256_CTX hash;
static uint16_t crc;
static uint8_t expected[32];
static uint8_t saved[512] __attribute__((aligned(4)));

static bool refuse(enum issue error) {
    progress.phase = REFUSED;
    progress.error = error;
    return false;
}
void validation_reset(void) {
    memset(&boot, 0, sizeof boot);
    memset(&progress, 0, sizeof progress);
}
// This is a snapshot, including during a failed validation. Never touch flash here.
struct report inspect(void) {
    struct report r = boot;
    r.ready = progress.phase == READY;
    return r;
}
static void read_mbr(uint32_t addr) {
    for (unsigned i = 0; i < sizeof table; i += CHUNK)
        fetch(addr + i, table + i, CHUNK);
}
static bool unchanged(void) {
    if (!geometry() || !mapping_ok() || !signature(boot.mbr) ||
        (boot.mbr == 0x2000 && signature(0x1000)))
        return false;
    read_mbr(boot.mbr);
    return !memcmp(saved, table, sizeof table);
}
bool validate_start(void) {
    if (progress.phase == STAGING || progress.phase == VERIFY || progress.phase == VERIFIED)
        return false;
    validation_reset();
    if (!geometry())
        return refuse(GEOMETRY);
    // Only the observed low-slot execution model is supported. Never infer the
    // running physical slot from matching bytes when two copies exist.
    if (!mapping_ok())
        return refuse(MAPPING);
    bool primary = signature(0x1000), backup = signature(0x2000);
    // A reset between the two writes of publish(), or of the ROM's install, leaves both signed.
    // The ROM takes sector 1 then, and so does this.
    if (!primary && !backup)
        return refuse(MBR);
    boot.mbr = primary ? 0x1000 : 0x2000;
    read_mbr(boot.mbr);
    memcpy(saved, table, sizeof table);
    const uint8_t *p = table + PART;
    if (p[4] != 0x60 || le(p + 8) != LOW / SECTOR)
        return refuse(MBR);
    boot.active = LOW;
    boot.target = HIGH;
    boot.length = le(p + 12);
    if (boot.length < 128 + TRSIZE || boot.length > LIMIT || boot.length % 4 ||
        !vectors(mapped(), boot.length))
        return refuse(MBR);
    // ROM may copy the staged application to LOW. Protect both extents.
    if (!records_clear(LOW, LIMIT) || !records_clear(HIGH, LIMIT) ||
        !records_clear(0x1000, 2 * SECTOR))
        return refuse(PARTITION);
    uint32_t ver;
    if (!trailer(LOW, boot.length, &ver) || ver != revision)
        return refuse(TRAILER);
    crc = 0;
    progress = (struct progress){ACTIVE_SCAN, 0, boot.length, NONE};
    return true;
}
static void verify_start(uint32_t size) {

    crc = 0;
    sha256_init(&hash);
    progress = (struct progress){VERIFY, 0, size, NONE};
}
void validate_tick(void) {
    bool active = progress.phase == ACTIVE_SCAN;
    if (!active && progress.phase != VERIFY)
        return;
    unsigned off = progress.offset, n = progress.total - off;
    if (n > CHUNK)
        n = CHUNK;
    fetch((active ? LOW : HIGH) + off, scratch, n);
    if (active && memcmp(scratch, mapped() + off, n)) {
        refuse(MISMATCH);
        return;
    }
    if (!active)
        sha256_update(&hash, scratch, n);
    crc = crc16(crc, scratch, n);
    progress.offset += n;
    if (progress.offset != progress.total)
        return;
    if (active) {
        if (crc != (saved[PART + 6] | saved[PART + 7] << 8))
            refuse(ACTIVE_CRC);
        else
            progress.phase = READY;
    } else {
        uint8_t result[32];
        finish(&hash, result);
        if (memcmp(result, expected, 32)) {
            refuse(STAGED_DATA);
            return;
        }
        progress.phase = VERIFIED;
    }
}
// Use the same primary and backup convention as stock. Publish a sector
// only after checking its contents. Leave sector 1 primary on success.
static bool write_table(uint32_t addr) {
    if (!erase_sector(addr))
        return false;
    for (unsigned i = 0; i < 512; i += 256) {
        unsigned n = i ? 254 : 256;
        if (!program(addr + i, table + i, n))
            return false;
        fetch(addr + i, scratch, n);
        if (memcmp(scratch, table + i, n))
            return false;
    }
    return program(addr + SIG, table + SIG, 2) && signature(addr);
}
static bool retire(uint32_t addr) {
    const uint8_t zero[2] = {0};
    return program(addr + SIG, zero, 2) && !signature(addr);
}
static bool publish(const struct report *boot, uint32_t size, uint16_t crc) {
    // Refuse to erase extra records in an unfamiliar sector layout.
    for (unsigned a = 0x1000; a <= 0x2000; a += SECTOR) {
        for (unsigned i = 512; i < SECTOR; i += sizeof scratch) {
            fetch(a + i, scratch, sizeof scratch);
            for (unsigned k = 0; k < sizeof scratch; k++)
                if (scratch[k] != 255)
                    return false;
        }
    }
    if (boot->mbr == 0x1000 && (!write_table(0x2000) || !retire(0x1000)))
        return false;
    uint8_t *p = table + PART;
    p[6] = crc;
    p[7] = crc >> 8;
    put(p + 8, boot->target >> 12);
    put(p + 12, size);
    if (!write_table(0x1000))
        return false;
    // Committed: the ROM installs from sector 1 whether or not the backup is retired.
    (void)retire(0x2000);
    return true;
}
static struct {
    struct report boot;
    uint32_t size, pos;
    uint16_t crc;
} raw;
#include "stage12.inc"
void raw_cancel(void) {
    memset(&stage, 0, sizeof stage);
    if (raw.size && progress.phase != REFUSED)
        validation_reset();
    memset(&raw, 0, sizeof raw);
}
bool raw_begin(uint32_t size, uint16_t crc) {
    if (raw.size)
        return false;
    if (size < 128 || size > LIMIT)
        return false;
    raw.boot = inspect();
    if (!raw.boot.ready || !unchanged())
        return false;
    progress = (struct progress){STAGING, 0, size, NONE};
    raw.size = size;
    raw.crc = crc;
    return true;
}
bool raw_commit(void) {
    uint32_t ver;
    bool ok = stage.version > revision && raw.size && raw.pos == raw.size &&
              progress.phase == VERIFIED && crc == raw.crc && trailer(HIGH, raw.size, &ver) &&
              ver == stage.version && unchanged() && publish(&raw.boot, raw.size, crc);
    raw_cancel();
    return ok;
}
