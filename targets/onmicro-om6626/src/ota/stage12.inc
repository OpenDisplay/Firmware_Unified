// Included by update.c in the OTA build. Reuse its MBR checks,
// private staging cursor, SHA finalization, and bounded flash primitives.
enum operation { QUIET, ERASE, WRITE, COMPARE };
static struct {
    enum operation op;
    const uint8_t *data;
    unsigned len, page;
    uint32_t version;

    uint8_t blocks[LIMIT / SECTOR][32];
    SHA256_CTX scan;
    uint32_t partial_crc;
} stage;

static void hash_ram(const uint8_t *p, unsigned n, uint8_t out[32]) {
    SHA256_CTX ctx;
    sha256_init(&ctx);
    sha256_update(&ctx, (uint8_t *)p, n);
    finish(&ctx, out);
}

// The build fixes the accepted format. Packet contents cannot disable signing.
bool ota_manifest(const uint8_t *p, unsigned len) {
#ifdef OD_OM66_OTA_SIGNED
    const unsigned tail = 64;
    const char *marker = "OT12";
#else
    const unsigned tail = 32;
    const char *marker = "OU12";
#endif
    if (len < 96 + tail || memcmp(p + 24, marker, 4) || memcmp(p + 32, target_id, 32))
        return false;
    unsigned size = le(p + 20);
    if (size < 128 + TRSIZE || size > LIMIT || size % 4 || le(p + 28) <= revision)
        return false;
    unsigned bytes = ((size + SECTOR - 1) / SECTOR) * 32;
    if (len != 96 + bytes + tail)
        return false;
    uint8_t h[32];
    hash_ram(p, len - tail, h);
#ifdef OD_OM66_OTA_SIGNED
    if (!ota_signed_hash(h, p + len - tail))
#else
    if (memcmp(h, p + len - tail, sizeof h))
#endif
        return false;
    stage.version = le(p + 28);
    memcpy(expected, p + 64, 32);
    memcpy(stage.blocks, p + 96, bytes);
    return true;
}

// Reconstruct the durable prefix from flash alone. Always request the final
// object again so SELECT cannot imply successful publication after a reset.
bool ota_resume_tick(uint32_t *offset, uint32_t *running) {
    if (!stage.version || !raw.size || raw.size - raw.pos <= SECTOR)
        return true;
    if (!stage.page) {
        sha256_init(&stage.scan);
        stage.partial_crc = *running;
    }
    fetch(HIGH + raw.pos + stage.page, scratch, sizeof scratch);
    sha256_update(&stage.scan, scratch, sizeof scratch);
    uint32_t c = ~stage.partial_crc;
    for (unsigned i = 0; i < sizeof scratch; i++) {
        c ^= scratch[i];
        for (unsigned k = 0; k < 8; k++)
            c = (c >> 1) ^ (0xedb88320u & -(c & 1));
    }
    stage.partial_crc = ~c;
    stage.page += sizeof scratch;
    if (stage.page < SECTOR)
        return false;
    stage.page = 0;
    uint8_t h[32];
    finish(&stage.scan, h);
    if (memcmp(h, stage.blocks[raw.pos / SECTOR], 32))
        return true;
    *running = stage.partial_crc;
    *offset = progress.offset = raw.pos += SECTOR;
    return false;
}

bool ota_queue(uint32_t pos, const uint8_t *data, unsigned n) {
    if (stage.op != QUIET || progress.phase != STAGING || !mapping_ok() || !raw.size ||
        pos != raw.pos || pos % SECTOR || !n || n > SECTOR || n > raw.size - pos ||
        (n != SECTOR && pos + n != raw.size) || (!pos && !vectors(data, raw.size)))
        return false;
    if (!stage.version)
        return false;
    {
        uint8_t h[32];
        hash_ram(data, n, h);
        if (memcmp(h, stage.blocks[pos / SECTOR], 32))
            return false;
    }
    stage.data = data;
    stage.len = n;
    stage.page = 0;
    stage.op = ERASE;
    return true;
}

enum ota_result ota_tick(void) {
    unsigned addr = HIGH + raw.pos + stage.page, n = stage.len - stage.page;
    if (n > sizeof scratch)
        n = sizeof scratch;
    if (!mapping_ok() || progress.phase != STAGING || !raw.size)
        return OTA_ERROR;
    switch (stage.op) {
    case ERASE:
        if (!unchanged() || !erase_sector(addr))
            return OTA_ERROR;
        stage.op = WRITE;
        break;
    case WRITE:
        if (!program(addr, stage.data + stage.page, n))
            return OTA_ERROR;
        stage.op = COMPARE;
        break;
    case COMPARE:
        fetch(addr, scratch, n);
        if (memcmp(scratch, stage.data + stage.page, n)) {
            return OTA_ERROR;
        }
        stage.page += n;
        if (stage.page < stage.len) {
            stage.op = WRITE;
            break;
        }
        raw.pos += stage.len;
        progress.offset = raw.pos;
        stage.op = QUIET;
        if (raw.pos == raw.size)
            verify_start(raw.size);
        return OTA_DONE;
    default:
        return OTA_ERROR;
    }
    return OTA_WAIT;
}
