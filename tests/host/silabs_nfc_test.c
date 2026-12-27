/* silabs_nfc_test.c -- what the BG22 writes to its NFC chip, read back the way a phone does: the
 * length from the attribute block, then the blocks after it. A block that the chip cannot be asked
 * for in one byte of offset is out of reach for the firmware. */
#include "od_check.h"

#include "em_gpio.h"
#include "od_hal_i2c.h"
#include "opendisplay_protocol.h"
#include "sl_core.h"
#include "sl_udelay.h"

#include <string.h>

static struct chip {
    uint8_t attributes[16];
    uint8_t blocks[1024];
} chip;

static GPIO_Port_TypeDef s_od_nfc_scl_port, s_od_nfc_sda_port, s_od_nfc_pwr_port;
static uint8_t s_od_nfc_scl_pin, s_od_nfc_sda_pin, s_od_nfc_pwr_pin, s_od_nfc_bus_instance;
static bool s_od_nfc_has_pwr_pin;

int od_hal_i2c_write(uint8_t bus_id, uint8_t addr7, const uint8_t *data, uint16_t len)
{
    (void)bus_id;
    if (addr7 == 0x48u && len == 17u) {
        memcpy(chip.attributes, &data[1], 16u);
    } else if (addr7 == 0x40u && len == 17u) {
        memcpy(&chip.blocks[data[0]], &data[1], 16u);
    }
    return OD_HAL_I2C_OK;
}

int od_hal_i2c_write_read(uint8_t bus_id, uint8_t addr7, const uint8_t *tx, uint16_t tx_len,
                          uint8_t *rx, uint16_t rx_len)
{
    (void)bus_id;
    (void)tx;
    (void)tx_len;
    memset(rx, 0, rx_len);
    if (addr7 == 0x48u) {
        memcpy(rx, chip.attributes, rx_len);
    }
    return OD_HAL_I2C_OK;
}

#include "silabs_nfc.inc"

static uint8_t content[512];

/* The record that a phone has to find for a content of n bytes. */
static uint16_t record(uint8_t type, uint16_t n, uint8_t *out)
{
    static const uint8_t text[] = { 0xD1u, 1u, 0u, 'T', 2u, 'e', 'n' };
    static const uint8_t link[] = { 0xD1u, 1u, 0u, 'U', 0u };
    uint16_t head = 0u;

    if (type == OD_NFC_REC_MIME || type == OD_NFC_REC_WELL_KNOWN_RAW) {
        /* The content starts with the length of its type and the type. */
        out[0] = type == OD_NFC_REC_MIME ? 0xD2u : 0xD1u;
        out[1] = content[0];
        out[2] = (uint8_t)(n - 1u - content[0]);
        memcpy(&out[3], &content[1], n - 1u);
        return (uint16_t)(n + 2u);
    }
    if (type == OD_NFC_REC_TEXT) {
        head = sizeof text;
        memcpy(out, text, head);
        out[2] = (uint8_t)(n + 3u);
    } else if (type == OD_NFC_REC_URI) {
        head = sizeof link;
        memcpy(out, link, head);
        out[2] = (uint8_t)(n + 1u);
    }
    memcpy(&out[head], content, n);
    return (uint16_t)(head + n);
}

/* The longest content the firmware takes. Whatever it takes, a phone reads; whatever it refuses
 * leaves the chip as it was. */
static uint16_t longest(uint8_t type)
{
    uint8_t want[600];
    uint16_t best = 0u;
    uint16_t damaged = 0u;
    uint16_t touched = 0u;

    for (uint16_t n = 1u; n <= sizeof content; n++) {
        const struct chip before = chip;
        const uint16_t len = record(type, n, want);

        if (!od_nfc_write_record_raw(type, content, n)) {
            touched += memcmp(&chip, &before, sizeof chip) != 0;
            continue;
        }
        best = n;
        damaged += ((chip.attributes[12] << 8) | chip.attributes[13]) != len ||
                   memcmp(&chip.blocks[16], want, len) != 0;
    }
    CHECK(damaged == 0u);
    CHECK(touched == 0u);
    return best;
}

int main(void)
{
    for (unsigned i = 0u; i < sizeof content; i++) {
        content[i] = (uint8_t)(i * 7u + 1u);
    }
    CASE("text");
    CHECK(longest(OD_NFC_REC_TEXT) == 233u);
    CASE("link");
    CHECK(longest(OD_NFC_REC_URI) == 235u);
    CASE("whole record");
    CHECK(longest(OD_NFC_REC_RAW_NDEF) == 240u);
    memcpy(content, "\012text/vcard", 11u);
    CASE("contact card");
    CHECK(longest(OD_NFC_REC_MIME) == 238u);
    CASE("record of another type");
    CHECK(longest(OD_NFC_REC_WELL_KNOWN_RAW) == 238u);
    return OD_CHECK_REPORT("silabs_nfc");
}
