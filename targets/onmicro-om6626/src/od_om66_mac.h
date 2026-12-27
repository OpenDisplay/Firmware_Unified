/* The tag's BLE address: the factory one the stock firmware uses, so a SlideTag keeps its
 * address across stock -> OpenDisplay -> stock.
 *
 * The stock firmware keeps it in its CONF sector (OD_OM66_CONF_ADDR): records from +0x100 as
 * [tag][len LE16][value], tag 1 with length 6 the address, least significant byte first. When
 * there is none (another board, an erased tag), od_om66_mac() makes a random static address
 * once and keeps it in the secrets record (od_om66_store_mac_*), because the address is also
 * the SEC2 device id: one that changed at every boot would strand a claimed tag. */
#ifndef OD_OM66_MAC_H
#define OD_OM66_MAC_H

#include <stdbool.h>
#include <stdint.h>

#define OD_OM66_CONF_RECORDS 0x100u
#define OD_OM66_CONF_TAG_MAC 0x01u
#define OD_OM66_CONF_END     0xFFu

/* The factory address from a copy of the CONF sector; false when it holds none. */
static inline bool od_om66_mac_from_conf(const uint8_t *conf, uint32_t len, uint8_t mac[6])
{
    uint32_t off = OD_OM66_CONF_RECORDS;
    unsigned i, ones = 0u, zeros = 0u;

    while (off + 3u <= len && conf[off] != OD_OM66_CONF_END) {
        const uint32_t n = (uint32_t)conf[off + 1u] | ((uint32_t)conf[off + 2u] << 8);

        if (off + 3u + n > len) {
            return false;
        }
        if (conf[off] == OD_OM66_CONF_TAG_MAC) {
            if (n != 6u) {
                return false;
            }
            for (i = 0u; i < 6u; ++i) {
                mac[i] = conf[off + 3u + i];
                ones += mac[i] == 0xFFu;
                zeros += mac[i] == 0x00u;
            }
            return ones != 6u && zeros != 6u;
        }
        off += 3u + n;
    }
    return false;
}

/* The address to advertise with (od_om66_hal.c): the factory one, else the kept random one,
 * else a new random static address, kept for every later boot. */
void od_om66_mac(uint8_t mac[6]);

#endif /* OD_OM66_MAC_H */
