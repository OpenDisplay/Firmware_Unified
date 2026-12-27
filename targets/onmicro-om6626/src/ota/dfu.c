#include "dfu.h"
#include "update.h"
#include "ota12.h"

#include "od_config_store.h"
enum { SCAN_PREFIX = 0x80, WRITE_OBJECT };
static uint32_t manifest_crc, manifest_len;

enum { CREATE = 1, SET_PRN = 2, CALC_CRC = 3, EXECUTE = 4, SELECT = 6, RESPONSE = 0x60 };
enum { OBJ_COMMAND = 1, OBJ_DATA = 2 };
enum {
    OK = 1,
    NOT_SUPPORTED = 2,
    INVALID_PARAM = 3,
    UNSUPPORTED_TYPE = 7,
    NOT_PERMITTED = 8,
    FAILED = 0x0a,
    EXT_ERROR = 0x0b,
    EXT_INIT_INVALID = 2
};
#define INIT_LEN 24u
#define ROM_ID 0x6626a100u
#define INIT_MAGIC 0x01bfdf55u

static uint8_t obj[SECTOR] __attribute__((aligned(4)));
static struct {
    uint8_t type; // object being received, 0 for none
    bool init_ok, started, finished;
    uint32_t want, have; // current object size and bytes received
    uint32_t size, done; // image size, bytes written to flash
    uint32_t crc, scrc;  // CRC32 of written bytes, of written plus received
    uint16_t crc16, prn, since;
} s;
static uint8_t pending;

bool dfu_pending(void) { return pending != 0; }
void dfu_expire(void) {
    raw_cancel();
    validation_reset();
    manifest_len = 0;
    memset(&s, 0, sizeof s);
    pending = 0;
}

// The shared CRC-32 is the one copy of the polynomial (tools/check.sh). Seeded with 0, the value
// is final at every step, which is how the object CRCs here have always been carried.
static uint32_t crc32(uint32_t crc, const uint8_t *p, unsigned n) {
    return od_config_store_crc32_update(crc, p, n);
}

// Header: magic, flags, reserved, descriptor count. One descriptor: type 0 (application),
// CRC-16/XMODEM of the image, ROM ID, image size. Matches stock R29/R30 and build.py.
static bool parse(const uint8_t *p, unsigned n) {
    uint32_t size = le(p + 20);
    return n >= INIT_LEN && le(p) == INIT_MAGIC && (p[10] | p[11] << 8) == 1 &&
           (p[12] | p[13] << 8) == 0 && le(p + 16) == ROM_ID && size >= 128 && size <= LIMIT;
}

static unsigned position(uint8_t *rsp) {
    uint32_t off = s.done, crc = s.crc;
    if (s.type == OBJ_COMMAND) {
        off = s.have;
        crc = crc32(0, obj, s.have);
    } else if (s.type == OBJ_DATA) {
        off = s.done + s.have;
        crc = s.scrc;
    }
    put(rsp + 3, off);
    put(rsp + 7, crc);
    return 11;
}

static uint8_t execute(void) {
    if (s.type == OBJ_COMMAND) {
        if (s.have != s.want)
            return NOT_PERMITTED;
        s.type = 0;
        unsigned len = s.have;
        dfu_expire();
        if (!parse(obj, len) || !ota_manifest(obj, len) || !validate_start()) {
            dfu_expire();
            return EXT_ERROR;
        }
        manifest_len = len;
        manifest_crc = crc32(0, obj, len);
        s.size = le(obj + 20);
        s.crc16 = obj[14] | obj[15] << 8;
        pending = SCAN_PREFIX;
        return 0;
    }
    if (s.type != OBJ_DATA || !s.want || s.have != s.want)
        return NOT_PERMITTED;
    if (!ota_queue(s.done, obj, s.have)) {
        dfu_expire();
        return FAILED;
    }
    pending = WRITE_OBJECT;
    return 0;
}
static unsigned finish_data(void) {
    if (!raw_commit()) {
        dfu_expire();
        return FAILED;
    }
    s.finished = true;
    s.started = false;
    return OK;
}

unsigned dfu_control(const uint8_t *req, unsigned n, uint8_t *rsp) {
    if (pending)
        return 0;
    uint8_t op = n ? req[0] : 0;
    rsp[0] = RESPONSE;
    rsp[1] = op;
    rsp[2] = INVALID_PARAM;
    if (op == SELECT && n == 2) {
        uint32_t max = req[1] == OBJ_COMMAND ? DFU_CMD_MAX : SECTOR;
        if (req[1] != OBJ_COMMAND && req[1] != OBJ_DATA) {
            rsp[2] = UNSUPPORTED_TYPE;
            return 3;
        }
        put(rsp + 3, max);
        if (req[1] == OBJ_COMMAND) {
            put(rsp + 7, s.init_ok ? manifest_len : 0);
            put(rsp + 11, s.init_ok ? manifest_crc : 0);
        } else {
            bool open = s.type == OBJ_DATA;
            put(rsp + 7, s.done + (open ? s.have : 0));
            put(rsp + 11, open ? s.scrc : s.crc);
        }
        rsp[2] = OK;
        return 15;
    }
    if (op == CREATE && n == 6) {
        uint32_t size = le(req + 2);
        if (req[1] == OBJ_COMMAND) {
            // Re-sending the init packet is how a host resumes; execute() decides.
            if (size >= 160 && size <= DFU_CMD_MAX) {
                s.type = OBJ_COMMAND;
                s.want = size;
                s.have = 0;
                rsp[2] = OK;
            }
        } else if (req[1] == OBJ_DATA) {
            if (!s.init_ok || !s.started || s.finished)
                rsp[2] = NOT_PERMITTED;
            else if (size && size <= SECTOR && size <= s.size - s.done &&
                     (size == SECTOR || s.done + size == s.size)) {
                s.type = OBJ_DATA;
                s.want = size;
                s.have = s.since = 0;
                s.scrc = s.crc;
                rsp[2] = OK;
            }
        } else
            rsp[2] = UNSUPPORTED_TYPE;
        return 3;
    }
    if (op == SET_PRN && n == 3) {
        s.prn = req[1] | req[2] << 8;
        s.since = 0;
        rsp[2] = OK;
        return 3;
    }
    if (op == CALC_CRC && n == 1) {
        rsp[2] = OK;
        return position(rsp);
    }
    if (op == EXECUTE && n == 1) {
        rsp[2] = execute();
        if (pending)
            return 0;
        if (rsp[2] == EXT_ERROR) {
            rsp[3] = EXT_INIT_INVALID;
            return 4;
        }
        return 3;
    }
    if (op != SELECT && op != CREATE && op != SET_PRN && op != CALC_CRC && op != EXECUTE)
        rsp[2] = NOT_SUPPORTED;
    return 3;
}

bool dfu_packet(const uint8_t *data, unsigned n) {
    // Excess bytes are dropped; CALC_CRC then shows the host a short object.
    if (pending || !s.type || !n || n > s.want - s.have)
        return false;
    memcpy(obj + s.have, data, n);
    s.have += n;
    if (s.type == OBJ_DATA)
        s.scrc = crc32(s.scrc, data, n);
    if (!s.prn || ++s.since < s.prn)
        return false;
    s.since = 0;
    return true;
}

unsigned dfu_receipt(uint8_t *rsp) {
    rsp[0] = RESPONSE;
    rsp[1] = CALC_CRC;
    rsp[2] = OK;
    return position(rsp);
}

unsigned dfu_poll(uint8_t *rsp) {
    if (!pending || progress.phase == ACTIVE_SCAN || progress.phase == VERIFY)
        return 0;
    if (pending == SCAN_PREFIX || pending == WRITE_OBJECT) {
        rsp[0] = RESPONSE;
        rsp[1] = EXECUTE;
        rsp[2] = FAILED;
        if (pending == SCAN_PREFIX) {
            if (!s.started && !(s.started = raw_begin(s.size, s.crc16))) {
                dfu_expire();
                return 3;
            }
            if (!ota_resume_tick(&s.done, &s.crc))
                return 0;
            s.init_ok = true;
            s.scrc = s.crc;
        } else {
            enum ota_result result = ota_tick();
            if (result == OTA_WAIT)
                return 0;
            if (result == OTA_ERROR) {
                dfu_expire();
                return 3;
            }
            s.done += s.have;
            s.crc = s.scrc;
            s.want = s.have = 0;
            if (s.done == s.size) {
                pending = EXECUTE;
                return 0;
            }
        }
        pending = 0;
        rsp[2] = OK;
        return 3;
    }
    uint8_t op = pending;
    pending = 0;
    rsp[0] = RESPONSE;
    rsp[1] = op;
    rsp[2] = op == EXECUTE ? finish_data() : FAILED;
    return 3;
}

bool dfu_busy(void) { return s.started; }
bool dfu_finished(void) { return s.finished; }
