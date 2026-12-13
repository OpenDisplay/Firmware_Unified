#include "od_check.h"
#include "od_config_tlv.h"
#include "od_flash_nor.h"
#include "od_store_registry.h"

#include <string.h>

enum { LEGACY_ID = 3u, CARRIER_ID = 14u, CARD_ID = 27u };
static const od_store_binding_t legacy = {
    .id = LEGACY_ID, .kind = OD_STORE_KIND_SPI_NOR, .route = 0u, .chip_select = 25u,
    .length = 2u * 1024u * 1024u,
};
static const od_store_binding_t approved[] = {
    {.id = CARRIER_ID, .kind = OD_STORE_KIND_SPI_NOR, .route = 1u, .chip_select = 9u,
     .length = 4u * 1024u * 1024u},
    {.id = CARD_ID, .kind = OD_STORE_KIND_SD, .route = 0u, .chip_select = 12u},
};
static const uint8_t carrier_packet[] = {0u, OD_PKT_STORE_BINDINGS, 3u, 0u, 0u, 1u, CARRIER_ID};
static const uint8_t card_packet[] = {0u, OD_PKT_STORE_BINDINGS, 3u, 0u, 0u, 1u, CARD_ID};

static od_span_t blob(uint8_t *bytes, od_span_t baseline, od_span_t packets)
{
    bytes[0] = 0u;
    bytes[1] = 0u;
    bytes[2] = 1u;
    size_t len = OD_CFG_TLV_HEADER_LEN;
    if (baseline.n != 0u) {
        memcpy(bytes + len, baseline.p, baseline.n);
        len += baseline.n;
    }
    if (packets.n != 0u) {
        memcpy(bytes + len, packets.p, packets.n);
        len += packets.n;
    }
    const uint16_t crc = od_config_tlv_crc16(od_span_make(bytes, len));
    bytes[len++] = (uint8_t)crc;
    bytes[len++] = (uint8_t)(crc >> 8);
    return od_span_make(bytes, len);
}

static bool reload(od_store_registry_t *registry, od_span_t baseline, od_span_t packets,
                   const od_store_binding_t *catalogue, size_t count)
{
    uint8_t bytes[96];
    return od_store_registry_reload(registry, &legacy, 1u, LEGACY_ID, catalogue, count,
                                    blob(bytes, baseline, packets));
}

static void reject(od_store_registry_t *registry, od_span_t baseline, od_span_t packets,
                   const od_store_binding_t *catalogue, size_t count)
{
    const od_store_binding_t *before = od_store_registry_find(registry, CARRIER_ID);
    const od_store_binding_t *source = od_store_registry_legacy(registry);
    CHECK(before != NULL && source != NULL);
    CHECK(!reload(registry, baseline, packets, catalogue, count));
    CHECK(od_store_registry_find(registry, CARRIER_ID) == before);
    CHECK(od_store_registry_legacy(registry) == source);
    CHECK(od_store_registry_find(registry, CARD_ID) == NULL);
    CHECK(before != NULL && before->chip_select == approved[0].chip_select);
    CHECK(source != NULL && source->id == LEGACY_ID);
    CHECK(registry->count == 2u);
}

static void valid_reload_and_old_host_rewrite(void)
{
    od_store_registry_t registry = {0};
    od_store_binding_t temporary = approved[0];
    const uint8_t old_host_edit[] = {3u, 0xE3u, 1u, 0u, 0x6Au};

    CASE("published descriptors outlive config and its temporary descriptor table");
    CHECK(reload(&registry, od_span_none(), od_span_make(carrier_packet, sizeof carrier_packet),
                 &temporary, 1u));
    temporary.chip_select = 1u;
    const od_store_binding_t *bound = od_store_registry_find(&registry, CARRIER_ID);
    CHECK(bound != NULL && bound->chip_select == approved[0].chip_select);
    CHECK(od_store_registry_legacy(&registry)->id == LEGACY_ID);

    CASE("a legacy edit that preserves the opaque packet retains its binding");
    CHECK(reload(&registry, od_span_make(old_host_edit, sizeof old_host_edit),
                 od_span_make(carrier_packet, sizeof carrier_packet), approved, 2u));
    CHECK(od_store_registry_find(&registry, CARRIER_ID) != NULL);
    CHECK(od_store_registry_legacy(&registry)->id == LEGACY_ID);

    CASE("a legacy edit that drops the opaque packet removes only the selected addition");
    CHECK(reload(&registry, od_span_make(old_host_edit, sizeof old_host_edit),
                 od_span_none(), approved, 2u));
    CHECK(od_store_registry_find(&registry, CARRIER_ID) == NULL);
    CHECK(od_store_registry_legacy(&registry)->id == LEGACY_ID);
    CHECK(registry.count == 1u);

    CASE("explicit clear restores implicit descriptors");
    CHECK(reload(&registry, od_span_none(), od_span_make(carrier_packet, sizeof carrier_packet),
                 approved, 2u));
    CHECK(od_store_registry_reload(&registry, &legacy, 1u, LEGACY_ID, approved, 2u, od_span_none()));
    CHECK(od_store_registry_find(&registry, CARRIER_ID) == NULL);
    CHECK(od_store_registry_legacy(&registry)->id == LEGACY_ID);
}

static void malformed_records(void)
{
    od_store_registry_t registry = {0};
    CHECK(reload(&registry, od_span_none(), od_span_make(carrier_packet, sizeof carrier_packet),
                 approved, 2u));

    static const uint8_t bad[][9] = {
        {0u, OD_PKT_STORE_BINDINGS, 3u, 0u, 0u, 1u},                  /* truncated */
        {0u, OD_PKT_STORE_BINDINGS, 3u, 0u, 1u, 1u, CARRIER_ID},      /* version */
        {0u, OD_PKT_STORE_BINDINGS, 2u, 0u, 0u, 0u},                  /* empty */
        {0u, OD_PKT_STORE_BINDINGS, 4u, 0u, 0u, 2u, CARRIER_ID, CARRIER_ID},
        {0u, OD_PKT_STORE_BINDINGS, 5u, 0u, 0u, 3u, CARRIER_ID, CARD_ID, LEGACY_ID},
        {0u, OD_PKT_STORE_BINDINGS, 4u, 0u, 0u, 1u, CARRIER_ID, CARD_ID},
        {0u, OD_PKT_STORE_BINDINGS, 3u, 0u, 0u, 2u, CARRIER_ID},
        {0u, OD_PKT_STORE_BINDINGS, 3u, 0u, 0u, 1u, OD_STORE_ID_NONE},
        {0u, OD_PKT_STORE_BINDINGS, 3u, 0u, 0u, 1u, LEGACY_ID},
        {0u, OD_PKT_STORE_BINDINGS, 3u, 0u, 0u, 1u, 24u},             /* unapproved ID */
    };
    const size_t sizes[] = {6u, 7u, 6u, 8u, 9u, 8u, 7u, 7u, 7u, 7u};

    CASE("malformed, reserved, unapproved and implicit IDs leave the previous registry active");
    for (size_t i = 0u; i < sizeof sizes / sizeof sizes[0]; ++i) {
        reject(&registry, od_span_none(), od_span_make(bad[i], sizes[i]), approved, 2u);
    }

    CASE("duplicates and truncation after a valid packet cannot publish a partial selection");
    reject(&registry, od_span_make(carrier_packet, sizeof carrier_packet),
           od_span_make(carrier_packet, sizeof carrier_packet), approved, 2u);
    const uint8_t truncated[] = {0u, 0xE3u, 4u, 0u, 0u};
    reject(&registry, od_span_make(carrier_packet, sizeof carrier_packet),
           od_span_make(truncated, sizeof truncated), approved, 2u);
}

static void binding_conflicts(void)
{
    od_store_registry_t registry = {0};
    CHECK(reload(&registry, od_span_none(), od_span_make(carrier_packet, sizeof carrier_packet),
                 approved, 2u));

    CASE("no variant catalogue means the carrier pins have no approved owner");
    reject(&registry, od_span_none(), od_span_make(carrier_packet, sizeof carrier_packet), NULL, 0u);

    CASE("unsafe chip selects, aliased routes and inconsistent descriptor IDs are refused");
    od_store_binding_t aliases[] = {approved[0], approved[0]};
    aliases[0].chip_select = legacy.chip_select;
    reject(&registry, od_span_none(), od_span_make(carrier_packet, sizeof carrier_packet), aliases, 1u);
    aliases[0].chip_select = OD_STORE_CS_NONE;
    reject(&registry, od_span_none(), od_span_make(carrier_packet, sizeof carrier_packet), aliases, 1u);
    aliases[0] = approved[0];
    aliases[0].route = legacy.route;
    reject(&registry, od_span_none(), od_span_make(carrier_packet, sizeof carrier_packet), aliases, 1u);
    aliases[0] = approved[0];
    aliases[1].chip_select++;
    reject(&registry, od_span_none(), od_span_make(carrier_packet, sizeof carrier_packet), aliases, 2u);

    CASE("an active legacy FlashConfig signal cannot become the carrier chip select");
    const struct FlashConfig nor = {
        .flash_ic_type = OD_FLASH_IC_AUTO, .flags = OD_FLASH_FLAG_ENABLED,
        .mosi_pin = 6u, .sck_pin = 7u, .cs_pin = 8u, .miso_pin = 10u,
        .wp_pin = 11u, .hold_pin = 9u,
    };
    uint8_t nor_packet[2u + sizeof nor] = {0u, 0x2Bu};
    memcpy(nor_packet + 2u, &nor, sizeof nor);
    reject(&registry, od_span_make(nor_packet, sizeof nor_packet),
           od_span_make(carrier_packet, sizeof carrier_packet), approved, 2u);

    CASE("two distinct IDs cannot add two raw endpoints");
    const uint8_t both[] = {0u, OD_PKT_STORE_BINDINGS, 4u, 0u, 0u, 2u, CARRIER_ID, CARD_ID};
    aliases[1] = approved[0];
    aliases[1].id = CARD_ID;
    aliases[1].route++;
    aliases[1].chip_select++;
    reject(&registry, od_span_none(), od_span_make(both, sizeof both), aliases, 2u);

#if OD_STORE_REGISTRY_SD
    CASE("a qualified SD socket and NOR can coexist with legacy NOR");
    CHECK(reload(&registry, od_span_none(), od_span_make(both, sizeof both), approved, 2u));
    CHECK(registry.count == 3u);
    CHECK(od_store_registry_find(&registry, CARD_ID) != NULL);
    CHECK(od_store_registry_legacy(&registry)->id == LEGACY_ID);

    CASE("an active 0x2B SD record already owns the legacy socket");
    const struct FlashConfig sd = {
        .flash_ic_type = OD_FLASH_IC_SD_CARD, .mosi_pin = 10u, .sck_pin = 11u,
        .miso_pin = 12u, .cs_pin = 13u, .power_pin = 0xFFu,
    };
    uint8_t baseline[2u + sizeof sd] = {0u, 0x2Bu};
    memcpy(baseline + 2u, &sd, sizeof sd);
    CHECK(reload(&registry, od_span_none(), od_span_make(carrier_packet, sizeof carrier_packet),
                 approved, 2u));
    reject(&registry, od_span_make(baseline, sizeof baseline), od_span_make(card_packet, sizeof card_packet),
           approved, 2u);
#else
    CASE("raw-only builds refuse an SD assignment");
    reject(&registry, od_span_none(), od_span_make(card_packet, sizeof card_packet), approved, 2u);
#endif
}

int main(void)
{
    valid_reload_and_old_host_rewrite();
    malformed_records();
    binding_conflicts();
    return OD_CHECK_REPORT("store_bindings");
}
