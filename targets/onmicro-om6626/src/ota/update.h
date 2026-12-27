#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include "sha256.h"

#define LOW 0x4000u
#define HIGH 0x7a000u
#define LIMIT 0x51000u // OpenDisplay application slot
#define LINK 0x404000u
#define SECTOR 4096u
#define PART 0x17eu
#define SIG 510u
#define CHUNK 128u
#define TRSIZE 40u

// Platform operations are private to the updater. No raw writes over GATT.
void fetch(uint32_t addr, void *p, unsigned n);
bool erase_sector(uint32_t addr);
bool program(uint32_t addr, const uint8_t *p, unsigned n);
bool geometry(void);
const uint8_t *mapped(void);
extern const uint8_t target_id[32];
extern const uint32_t revision;

static inline uint32_t le(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
static inline void put(uint8_t *p, uint32_t x) { memcpy(p, &x, 4); }
static inline void finish(SHA256_CTX *c, uint8_t out[32]) {
    uint8_t tmp[32];
    sha256_final(c, tmp);
    // OnMicro SDK 8c6818d emits the digest least significant byte first.
    for (unsigned i = 0; i < 32; i++)
        out[i] = tmp[31 - i];
}
struct report {
    uint32_t mbr, active, length, target, ready;
};
struct report inspect(void);
bool raw_begin(uint32_t size, uint16_t crc);
bool raw_commit(void);
void raw_cancel(void);

// A tick reads at most one CHUNK of application data. No automatic scans at boot.
enum phase { IDLE, ACTIVE_SCAN, READY, STAGING, VERIFY, VERIFIED, REFUSED };
enum issue { NONE, GEOMETRY, MBR, MAPPING, PARTITION, TRAILER, ACTIVE_CRC, MISMATCH, STAGED_DATA };
struct progress {
    uint32_t phase, offset, total, error;
};
extern struct progress progress;
bool mapping_ok(void);
bool validate_start(void);
void validate_tick(void);
void validation_reset(void);
