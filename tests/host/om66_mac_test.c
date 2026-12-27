/* om66_mac_test.c -- the factory address from the stock firmware's CONF sector
 * (targets/onmicro-om6626/src/od_om66_mac.h). Records start at +0x100 as [tag][len LE16][value];
 * tag 1 with length 6 is the MAC, least significant byte first. */
#include "od_om66_mac.h"

#include <stdio.h>
#include <string.h>

static unsigned g_checks, g_failures;
#define CHECK(c)                                                                \
    do {                                                                        \
        ++g_checks;                                                             \
        if (!(c)) {                                                             \
            ++g_failures;                                                       \
            printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                  \
        }                                                                       \
    } while (0)

static uint8_t conf[0x1000];

static void blank(void)
{
    memset(conf, 0xFF, sizeof conf);
}

int main(void)
{
    /* The maintainer's SlideTag, address 4B:12:64:08:69:68. */
    static const uint8_t rec[] = { 0x01, 0x06, 0x00, 0x68, 0x69, 0x08, 0x64, 0x12, 0x4B };
    static const uint8_t want[6] = { 0x68, 0x69, 0x08, 0x64, 0x12, 0x4B };
    uint8_t mac[6];

    blank();
    memcpy(&conf[0x100], rec, sizeof rec);
    CHECK(od_om66_mac_from_conf(conf, sizeof conf, mac) && memcmp(mac, want, 6) == 0);

    /* after another record */
    blank();
    memcpy(&conf[0x100], (const uint8_t[]){ 0x07, 0x02, 0x00, 0xAA, 0xBB }, 5);
    memcpy(&conf[0x105], rec, sizeof rec);
    CHECK(od_om66_mac_from_conf(conf, sizeof conf, mac) && memcmp(mac, want, 6) == 0);

    blank(); /* no record */
    CHECK(!od_om66_mac_from_conf(conf, sizeof conf, mac));

    blank(); /* wrong length */
    memcpy(&conf[0x100], (const uint8_t[]){ 0x01, 0x05, 0x00, 1, 2, 3, 4, 5 }, 8);
    CHECK(!od_om66_mac_from_conf(conf, sizeof conf, mac));

    blank(); /* all-FF and all-00 values are no address */
    memcpy(&conf[0x100], (const uint8_t[]){ 0x01, 0x06, 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF }, 9);
    CHECK(!od_om66_mac_from_conf(conf, sizeof conf, mac));
    memcpy(&conf[0x100], (const uint8_t[]){ 0x01, 0x06, 0x00, 0, 0, 0, 0, 0, 0 }, 9);
    CHECK(!od_om66_mac_from_conf(conf, sizeof conf, mac));

    blank(); /* a record running past the sector is not read */
    memcpy(&conf[0xFFD], (const uint8_t[]){ 0x07, 0x40, 0x00 }, 3);
    memcpy(&conf[0x100], (const uint8_t[]){ 0x07, 0x00, 0x0F }, 3);
    CHECK(!od_om66_mac_from_conf(conf, sizeof conf, mac));

    CHECK(!od_om66_mac_from_conf(conf, 0x100u, mac)); /* too short to hold records */

    printf("om66_mac: %u checks, %u failures\n", g_checks, g_failures);
    return g_failures == 0u ? 0 : 1;
}
