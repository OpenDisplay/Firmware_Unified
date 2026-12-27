#include "od_check.h"
#include "od_flash_nor.h"
#include "od_store_registry.h"

enum { INTERNAL, MODULE, CARRIER, CARD };
enum { INTERNAL_ID = 20u, MODULE_ID = 7u, CARRIER_ID = 190u, CARD_ID = 238u, OTHER_ID = 252u };
enum { SECTOR = OD_NOR_SECTOR_SIZE, NOR_LENGTH = 1u << 20 };

static const od_store_binding_t board[] = {
    [INTERNAL] = {.id = INTERNAL_ID, .kind = OD_STORE_KIND_INTERNAL, .route = 1u, .device = 0u,
                  .chip_select = OD_STORE_CS_NONE, .offset = SECTOR, .length = 2u * SECTOR},
    [MODULE] = {.id = MODULE_ID, .kind = OD_STORE_KIND_SPI_NOR, .route = 1u, .chip_select = 4u,
                .length = NOR_LENGTH},
    [CARRIER] = {.id = CARRIER_ID, .kind = OD_STORE_KIND_SPI_NOR, .route = 2u, .chip_select = 9u,
                 .length = 2u * NOR_LENGTH},
    [CARD] = {.id = CARD_ID, .kind = OD_STORE_KIND_SD, .route = 1u, .chip_select = 12u},
};

static const od_store_info_t full = {
    .mounted = true, .slot_count = OD_STORE_SLOT_MAX, .slot_stride = SECTOR, .capacity = NOR_LENGTH,
};
static const od_store_info_t absent = {0};

static void reject(od_store_registry_t *registry, const od_store_binding_t *bindings, size_t count,
                   uint8_t legacy_id)
{
    const od_store_registry_t previous = *registry;
    CHECK(!od_store_registry_init(registry, bindings, count, legacy_id));
    CHECK(registry->bindings == previous.bindings && registry->count == previous.count &&
          registry->legacy_id == previous.legacy_id);
}

static void selection_and_slots(void)
{
    CASE("stable board IDs survive reordering and changing discovery status");
    od_store_registry_t registry = {0};
    const od_store_binding_t reordered[] = {board[CARRIER], board[INTERNAL], board[MODULE]};
    const od_store_ref_t module_last = {.store_id = MODULE_ID, .slot = OD_STORE_SLOT_MAX - 1u};
    const od_store_ref_t carrier_last = {.store_id = CARRIER_ID, .slot = OD_STORE_SLOT_MAX - 1u};

    CHECK(od_store_registry_init(&registry, board, CARD, MODULE_ID));
    CHECK(od_store_registry_legacy(&registry) == &board[MODULE]);
    CHECK(od_store_registry_find(&registry, INTERNAL_ID) == &board[INTERNAL]);
    CHECK(od_store_registry_find(&registry, CARRIER_ID) == &board[CARRIER]);
    CHECK(od_store_registry_find(&registry, OTHER_ID) == NULL);
    CHECK(od_store_registry_find(&registry, OD_STORE_ID_NONE) == NULL);
    CHECK(od_store_registry_resolve(&registry, carrier_last, CARRIER_ID, &absent) == NULL);
    CHECK(od_store_registry_resolve(&registry, module_last, MODULE_ID, &full) == &board[MODULE]);
    CHECK(od_store_registry_resolve(&registry, module_last, CARRIER_ID, &full) == NULL);
    CHECK(od_store_registry_resolve(&registry, carrier_last, MODULE_ID, &full) == NULL);
    CHECK(od_store_registry_resolve(&registry, (od_store_ref_t){OTHER_ID, 0u},
                                    OTHER_ID, &full) == NULL);
    CHECK(od_store_registry_resolve(&registry, carrier_last, CARRIER_ID, &full) == &board[CARRIER]);

    CHECK(od_store_registry_init(&registry, reordered, CARD, MODULE_ID));
    CHECK(od_store_registry_legacy(&registry) == &reordered[2]);
    CHECK(od_store_registry_find(&registry, CARRIER_ID) == &reordered[0]);
    CHECK(od_store_registry_find(&registry, INTERNAL_ID) == &reordered[1]);
    CHECK(od_store_registry_find(&registry, MODULE_ID) == &reordered[2]);
    CHECK(od_store_registry_resolve(&registry, module_last, MODULE_ID, &absent) == NULL);
    CHECK(od_store_registry_legacy(&registry) == &reordered[2]);
    CHECK(od_store_registry_resolve(&registry, carrier_last, CARRIER_ID, &full) == &reordered[0]);

    CASE("only mounted, matching status can resolve a slot within both limits");
    CHECK(od_store_registry_resolve(&registry, module_last, MODULE_ID, &full) == &reordered[2]);
    od_store_info_t oversized = full;
    oversized.slot_count = UINT8_MAX;
    CHECK(od_store_registry_resolve(&registry, module_last, MODULE_ID, &oversized) == &reordered[2]);
    CHECK(od_store_registry_resolve(&registry, (od_store_ref_t){MODULE_ID, OD_STORE_SLOT_MAX},
                                    MODULE_ID, &oversized) == NULL);
    CHECK(od_store_registry_resolve(&registry, (od_store_ref_t){MODULE_ID, UINT8_MAX},
                                    MODULE_ID, &full) == NULL);
    od_store_info_t smaller = full;
    smaller.slot_count = 2u;
    smaller.capacity = 3u * SECTOR;
    CHECK(od_store_registry_resolve(&registry, (od_store_ref_t){MODULE_ID, 1u},
                                    MODULE_ID, &smaller) == &reordered[2]);
    CHECK(od_store_registry_resolve(&registry, (od_store_ref_t){MODULE_ID, 2u},
                                    MODULE_ID, &smaller) == NULL);
    CHECK(od_store_registry_resolve(&registry, module_last, MODULE_ID, &smaller) == NULL);
    smaller.mounted = false;
    CHECK(od_store_registry_resolve(&registry, (od_store_ref_t){MODULE_ID, 0u},
                                    MODULE_ID, &smaller) == NULL);
    CHECK(od_store_registry_resolve(&registry, module_last, MODULE_ID, NULL) == NULL);
    CHECK(od_store_registry_resolve(&registry, carrier_last, CARRIER_ID, &full) == &reordered[0]);

    CASE("no explicit legacy selection never picks the first available store");
    reject(&registry, board, CARD, OTHER_ID);
    CHECK(od_store_registry_init(&registry, board, CARD, OD_STORE_ID_NONE));
    CHECK(od_store_registry_legacy(&registry) == NULL);
    CHECK(od_store_registry_resolve(&registry, module_last, MODULE_ID, &full) == &board[MODULE]);
    CHECK(od_store_registry_init(&registry, NULL, 0u, OD_STORE_ID_NONE));
    CHECK(od_store_registry_legacy(&registry) == NULL);
    CHECK(od_store_registry_find(&registry, MODULE_ID) == NULL);
}

static void conflicting_bindings(void)
{
    od_store_registry_t registry = {0};
    CHECK(od_store_registry_init(&registry, board, CARD, MODULE_ID));

    CASE("duplicate store IDs, adapter routes, and SPI chip selects are rejected atomically");
    od_store_binding_t pair[] = {board[MODULE], board[CARRIER]};
    pair[1].id = MODULE_ID;
    reject(&registry, pair, 2u, MODULE_ID);
    pair[1] = board[CARRIER];
    pair[1].route = board[MODULE].route;
    reject(&registry, pair, 2u, MODULE_ID);
    pair[1] = board[CARRIER];
    pair[1].chip_select = board[MODULE].chip_select;
    pair[1].offset = NOR_LENGTH;
    reject(&registry, pair, 2u, MODULE_ID);
    pair[1] = board[CARRIER];
    pair[1].id = OD_STORE_ID_NONE;
    reject(&registry, pair, 2u, MODULE_ID);
    pair[1] = board[CARRIER];
    pair[1].chip_select = OD_STORE_CS_NONE;
    reject(&registry, pair, 2u, MODULE_ID);

    CASE("registry admits its maximum and rejects an oversized table");
    od_store_binding_t many[OD_STORE_REGISTRY_MAX + 1u];
    for (size_t i = 0u; i < OD_STORE_REGISTRY_MAX + 1u; ++i) {
        many[i] = board[MODULE];
        many[i].id = (uint8_t)(i + 1u);
        many[i].route = (uint8_t)i;
        many[i].chip_select = (uint8_t)(i + 20u);
    }
    reject(&registry, many, OD_STORE_REGISTRY_MAX + 1u, 1u);
    CHECK(od_store_registry_init(&registry, many, OD_STORE_REGISTRY_MAX, 1u));
    CHECK(od_store_registry_legacy(&registry) == &many[0]);
    CHECK(od_store_registry_find(&registry, OD_STORE_REGISTRY_MAX) ==
          &many[OD_STORE_REGISTRY_MAX - 1u]);
}

static void partition_bounds(void)
{
    od_store_registry_t registry = {0};
    od_store_binding_t alternate = board[INTERNAL];
    alternate.id = OTHER_ID;
    alternate.route = 5u;

    CASE("adjacent partitions on a chip and overlapping partitions on separate chips are valid");
    alternate.offset = board[INTERNAL].offset + board[INTERNAL].length;
    const od_store_binding_t adjacent[] = {alternate, board[INTERNAL]};
    CHECK(od_store_registry_init(&registry, adjacent, 2u, INTERNAL_ID));
    CHECK(od_store_registry_find(&registry, OTHER_ID) == &adjacent[0]);

    alternate.offset = 2u * SECTOR;
    od_store_binding_t pair[] = {board[INTERNAL], alternate};
    reject(&registry, pair, 2u, INTERNAL_ID);
    const od_store_binding_t reversed_overlap[] = {alternate, board[INTERNAL]};
    reject(&registry, reversed_overlap, 2u, INTERNAL_ID);
    const od_store_binding_t separate[] = {
        board[INTERNAL],
        {.id = OTHER_ID, .kind = OD_STORE_KIND_INTERNAL, .route = 5u, .device = 1u,
         .chip_select = OD_STORE_CS_NONE, .offset = 2u * SECTOR, .length = 2u * SECTOR},
    };
    CHECK(od_store_registry_init(&registry, separate, 2u, INTERNAL_ID));
    CHECK(od_store_registry_find(&registry, OTHER_ID) == &separate[1]);

    CASE("unaligned, empty, wrapped, and implicit overlapping ranges are rejected");
    pair[1] = adjacent[0];
    --pair[1].offset;
    reject(&registry, pair, 2u, INTERNAL_ID);
    pair[1] = adjacent[0];
    --pair[1].length;
    reject(&registry, pair, 2u, INTERNAL_ID);
    pair[1] = adjacent[0];
    pair[1].length = 0u;
    reject(&registry, pair, 2u, INTERNAL_ID);
    pair[1].offset = 0u;
    reject(&registry, pair, 2u, INTERNAL_ID);
    CHECK(od_store_registry_init(&registry, &pair[1], 1u, OTHER_ID));

    const od_store_binding_t high[] = {
        board[INTERNAL],
        {.id = OTHER_ID, .kind = OD_STORE_KIND_INTERNAL, .route = 5u,
         .chip_select = OD_STORE_CS_NONE, .offset = 0xffffe000u, .length = SECTOR},
    };
    CHECK(od_store_registry_init(&registry, high, 2u, INTERNAL_ID));
    pair[1] = high[1];
    pair[1].offset += SECTOR;
    reject(&registry, pair, 2u, INTERNAL_ID);
    pair[1] = board[MODULE];
    pair[1].length = 0u;
    reject(&registry, pair, 2u, INTERNAL_ID);
}

static void sd_selection(void)
{
    od_store_registry_t registry = {0};
    CHECK(od_store_registry_init(&registry, board, CARD, MODULE_ID));

#if OD_STORE_REGISTRY_SD
    CASE("an unselected card never replaces the raw legacy view");
    CHECK(od_store_registry_init(&registry, board, CARD + 1u, MODULE_ID));
    CHECK(od_store_registry_find(&registry, CARD_ID) == &board[CARD]);
    CHECK(od_store_registry_legacy(&registry) == &board[MODULE]);

    CASE("an absent selected card retains the legacy view without fallback");
    CHECK(od_store_registry_init(&registry, board, CARD + 1u, CARD_ID));
    const od_store_ref_t legacy = {CARD_ID, 0u};
    od_store_info_t card = {.slot_count = 10u, .backend = OD_FLASH_BACKEND_SD_CARD};
    CHECK(od_store_registry_legacy(&registry) == &board[CARD]);
    CHECK(od_store_registry_resolve(&registry, legacy, CARD_ID, &card) == NULL);
    CHECK(od_store_registry_resolve(&registry, legacy, MODULE_ID, &full) == NULL);
    CHECK(od_store_registry_resolve(&registry, (od_store_ref_t){MODULE_ID, 0u},
                                    MODULE_ID, &full) == &board[MODULE]);
    card.mounted = true;
    CHECK(od_store_registry_resolve(&registry, legacy, CARD_ID, &card) == &board[CARD]);
    CHECK(od_store_registry_legacy(&registry) == &board[CARD]);

    CASE("an SD socket cannot alias a NOR chip select or carry a raw extent");
    od_store_binding_t pair[] = {board[MODULE], board[CARD]};
    pair[1].chip_select = pair[0].chip_select;
    reject(&registry, pair, 2u, CARD_ID);
    pair[1].chip_select = OD_STORE_CS_NONE;
    reject(&registry, pair, 2u, CARD_ID);
    const od_store_binding_t virtual_socket[] = {board[INTERNAL], pair[1]};
    CHECK(od_store_registry_init(&registry, virtual_socket, 2u, CARD_ID));
    CHECK(od_store_registry_legacy(&registry) == &virtual_socket[1]);
    pair[1] = board[CARD];
    pair[1].length = SECTOR;
    reject(&registry, pair, 2u, CARD_ID);
#else
    CASE("a raw-only registry rejects SD bindings even if the card is inactive");
    reject(&registry, board, CARD + 1u, MODULE_ID);
    reject(&registry, board, CARD + 1u, CARD_ID);
    CHECK(od_store_registry_find(&registry, CARD_ID) == NULL);
    CHECK(od_store_registry_legacy(&registry) == &board[MODULE]);
#endif
}

int main(void)
{
    selection_and_slots();
    conflicting_bindings();
    partition_bounds();
    sd_selection();
    return OD_CHECK_REPORT("store_registry");
}
