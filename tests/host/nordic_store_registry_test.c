/* nordic_store_registry: the nRF52840's two image stores in the shared registry
 * (od_store_nordic.c), over the real legacy store (od_imgstore.c on od_flash_nor.c), the real
 * carrier flash session (od_carrier_nor.c, od_rail.c, od_carrier_pins.c) and two fakes:
 *
 *   - the module flash behind od_hal_spi, decoded per transaction;
 *   - the EN04 rail on P1.11 and U5 on P1.01/03/05/07, decoded from the clock edges.
 *
 * Both fakes count every command that could change the part (anything but wake, reset, identify,
 * status, read and power-down) and keep the bytes, so a case can show discovery wrote nothing. */
#include "nordic_store_fakes.inc"

/* ---- cases -------------------------------------------------------------------------------- */

static void registry_shape(void)
{
    const od_store_registry_t *r = od_store_inventory_app_registry();

    CASE("two stable locations, the module the legacy one");
    CHECK(r != NULL && r->count == 2u && r->legacy_id == OD_STORE_NORDIC_MODULE_ID);
    CHECK(od_store_registry_legacy(r) == binding(OD_STORE_NORDIC_MODULE_ID));
    CHECK(binding(OD_STORE_NORDIC_MODULE_ID)->kind == OD_STORE_KIND_SPI_NOR);
    CHECK(binding(OD_STORE_NORDIC_MODULE_ID)->chip_select == module_pins.cs);
    CHECK(binding(OD_STORE_NORDIC_MODULE_ID)->length == MODULE_SIZE);
    CHECK(binding(OD_STORE_NORDIC_CARRIER_ID)->kind == OD_STORE_KIND_SPI_NOR);
    CHECK(binding(OD_STORE_NORDIC_CARRIER_ID)->chip_select == CS);
    CHECK(binding(OD_STORE_NORDIC_CARRIER_ID)->length == CARRIER_SIZE);
    CHECK(binding(3u) == NULL);
}

static void identities_and_capacities(void)
{
    od_store_inventory_snapshot_t m, c;
    uint8_t jedec[3];
    uint32_t capacity = 0u;

    CASE("module: the legacy mount's JEDEC and 2 MiB, read-only with SLOT_LIST");
    fresh_board(true);
    CHECK(snap(OD_STORE_NORDIC_MODULE_ID, &m) == 0u);
    CHECK(m.location == OD_STORE_LOCATION_MODULE && m.state == OD_STORE_STATE_READ_ONLY);
    CHECK(m.proof != 0u && m.flags == OD_STORE_FLAG_SLOT_LIST);
    CHECK(m.frame_bytes == FRAME && m.region_bytes == MODULE_SIZE && m.erase_bytes == 4096u);
    CHECK(m.slot_count == od_store_status()->slot_count && m.stride_bytes == 16384u);
    CHECK(od_store_nordic_identity(OD_STORE_NORDIC_MODULE_ID, jedec, &capacity));
    CHECK(memcmp(jedec, mod_id, 3u) == 0 && capacity == MODULE_SIZE);
    CHECK(u5_commands == 0u && rail_rises == 0u);

    CASE("carrier: U5's JEDEC and 4 MiB through one session, then B9 and the rail released");
    CHECK(!od_store_nordic_identity(OD_STORE_NORDIC_CARRIER_ID, jedec, &capacity));
    CHECK(snap(OD_STORE_NORDIC_CARRIER_ID, &c) == 0u);
    CHECK(c.location == OD_STORE_LOCATION_CARRIER && c.state == OD_STORE_STATE_READ_ONLY);
    CHECK(c.proof != 0u && c.proof != m.proof && c.flags == OD_STORE_FLAG_SLOT_LIST);
    CHECK(c.frame_bytes == FRAME && c.region_bytes == CARRIER_SIZE && c.erase_bytes == 4096u);
    CHECK(c.slot_count == u5_geometry().slot_count && c.stride_bytes == 16384u);
    CHECK(od_store_nordic_identity(OD_STORE_NORDIC_CARRIER_ID, jedec, &capacity));
    CHECK(jedec[0] == 0x5Eu && jedec[1] == 0x40u && jedec[2] == 0x16u && capacity == CARRIER_SIZE);
    CHECK(u5_last == 0xB9u && !rail_on && carrier_parked());
    CHECK(rail_rises >= 1u && clean());

    CASE("the carrier's evidence is cached: a second INFO touches nothing");
    reset_counts();
    CHECK(snap(OD_STORE_NORDIC_CARRIER_ID, &c) == 0u && c.state == OD_STORE_STATE_READ_ONLY);
    CHECK(u5_commands == 0u && rail_rises == 0u);
}

static void slot_lists(void)
{
    od_store_inventory_snapshot_t m, c;
    od_store_slot_t s[4];
    uint32_t d0, d2;

    CASE("module images uploaded the legacy way are listed with their digests");
    fresh_board(true);
    d0 = module_upload(0u, 0x11u);
    d2 = module_upload(2u, 0x22u);
    reset_counts();
    CHECK(snap(OD_STORE_NORDIC_MODULE_ID, &m) == 0u);
    CHECK(list(OD_STORE_NORDIC_MODULE_ID, m.proof, 0u, 4u, s) == 0u);
    CHECK(s[0].state == OD_SLOT_VALID && s[0].digest == d0);
    CHECK(s[1].state == OD_SLOT_FREE);
    CHECK(s[2].state == OD_SLOT_VALID && s[2].digest == d2);
    CHECK(s[3].state == OD_SLOT_FREE);
    CHECK(mod_dpd && !mod_awake && u5_commands == 0u && clean());

    CASE("the external decode reads a module header exactly as the legacy store does");
    {
        const od_imgstore_info_t *g = od_store_status();
        od_store_slot_t legacy, decoded;
        const uint32_t at = od_imgstore_slot_address(g, 2u);

        od_flash_store_wake();
        CHECK(od_imgstore_slot(2u, &legacy));
        od_flash_store_sleep();
        CHECK(od_imgstore_decode_slot(g, od_span_make(&mod_mem[at], OD_IMGSTORE_SLOT_HEADER_SIZE),
                                      &decoded));
        CHECK(memcmp(&legacy, &decoded, sizeof legacy) == 0);
        memset(&decoded, 0xA5, sizeof decoded);
        CHECK(od_imgstore_decode_slot(g, od_span_make(&mod_mem[od_imgstore_slot_address(g, 1u)],
                                                      OD_IMGSTORE_SLOT_HEADER_SIZE), &decoded));
        CHECK(decoded.state == OD_SLOT_FREE && decoded.digest == 0u && decoded.width == 0u &&
              decoded.payload_len == 0u);
        CHECK(!od_imgstore_decode_slot(g, od_span_make(&mod_mem[at], OD_IMGSTORE_SLOT_HEADER_SIZE - 1u),
                                       &decoded));
    }

    CASE("carrier slots decode VALID, FREE, WRITING and a torn header as BAD");
    u5_slot(0u, OD_SLOT_VALID, 0xA1B2C3D4u, true);
    u5_slot(1u, OD_SLOT_WRITING, 0x01020304u, true);
    u5_slot(3u, OD_SLOT_VALID, 0x55667788u, false);
    reset_counts();
    CHECK(snap(OD_STORE_NORDIC_CARRIER_ID, &c) == 0u && c.state == OD_STORE_STATE_READ_ONLY);
    CHECK(list(OD_STORE_NORDIC_CARRIER_ID, c.proof, 0u, 4u, s) == 0u);
    CHECK(s[0].state == OD_SLOT_VALID && s[0].digest == 0xA1B2C3D4u && s[0].payload_len == FRAME);
    CHECK(s[0].width == 296u && s[0].height == 152u);
    CHECK(s[1].state == OD_SLOT_WRITING && s[1].digest == UINT32_MAX);
    CHECK(s[2].state == OD_SLOT_FREE);
    CHECK(s[3].state == OD_SLOT_BAD);
    CHECK(u5_last == 0xB9u && !rail_on && carrier_parked() && clean());

    CASE("a slot beyond the layout is a read failure, not a page");
    CHECK(list(OD_STORE_NORDIC_CARRIER_ID, c.proof, (uint8_t)(c.slot_count - 1u), 2u, s) ==
          OD_ERR_STORE_IO);
    CHECK(!rail_on && carrier_parked());
}

static void discovery_writes_nothing(void)
{
    static uint8_t mod_before[MODULE_SIZE];
    static uint8_t u5_before[CARRIER_SIZE];
    od_store_inventory_snapshot_t m, c;
    od_store_slot_t s[8];

    CASE("mount, discovery, INFO and SLOT_LIST on both stores: no program, erase or config write");
    fresh_board(true);
    (void)module_upload(1u, 0x33u);
    u5_slot(0u, OD_SLOT_VALID, 0x0BADF00Du, true);
    module_unmount();
    memcpy(mod_before, mod_mem, sizeof mod_before);
    memcpy(u5_before, u5_mem, sizeof u5_before);
    reset_counts();
    CHECK(module_mount(IDENTITY, FRAME));
    for (int round = 0; round < 3; round++) {
        CHECK(snap(OD_STORE_NORDIC_MODULE_ID, &m) == 0u);
        CHECK(snap(OD_STORE_NORDIC_CARRIER_ID, &c) == 0u);
        CHECK(list(OD_STORE_NORDIC_MODULE_ID, m.proof, 0u, 8u, s) == 0u);
        CHECK(list(OD_STORE_NORDIC_CARRIER_ID, c.proof, 0u, 8u, s) == 0u);
        CHECK(!od_store_inventory_app_detail(0u, (uint8_t[OD_STORE_INDEX_DETAIL_SIZE]){ 0 }));
    }
    CHECK(u5_mutations == 0u && mod_mutations == 0u && u5_reads != 0u);
    CHECK(memcmp(mod_before, mod_mem, sizeof mod_before) == 0);
    CHECK(memcmp(u5_before, u5_mem, sizeof u5_before) == 0);
    CHECK(clean());

    CASE("a foreign or incompatible carrier is described from its prefix and never written");
    reset_counts();
    CHECK(module_mount(IDENTITY, FRAME));
    u5_mem[0] = 0x42u;
    CHECK(snap(OD_STORE_NORDIC_CARRIER_ID, &c) == 0u && c.state == OD_STORE_STATE_FOREIGN);
    CHECK(c.proof == 0u && c.region_bytes == CARRIER_SIZE && c.erase_bytes == 4096u);
    u5_format(IDENTITY ^ 1u);
    CHECK(snap(OD_STORE_NORDIC_CARRIER_ID, &c) == 0u && c.state == OD_STORE_STATE_INCOMPATIBLE);
    CHECK(c.proof == 0u);
    CHECK(u5_mutations == 0u && clean());

    CASE("a factory-erased U5 is UNKNOWN, with its verified identity and capacity");
    memset(u5_mem, 0xFF, sizeof u5_mem);
    reset_counts();
    CHECK(snap(OD_STORE_NORDIC_CARRIER_ID, &c) == 0u && c.state == OD_STORE_STATE_UNKNOWN);
    CHECK(c.proof == 0u && c.flags == 0u && c.slot_count == 0u && c.stride_bytes == 0u);
    CHECK(c.region_bytes == CARRIER_SIZE && c.erase_bytes == 4096u);
    {
        uint8_t jedec[3];
        uint32_t capacity = 0u;

        CHECK(od_store_nordic_identity(OD_STORE_NORDIC_CARRIER_ID, jedec, &capacity));
        CHECK(memcmp(jedec, u5_id, 3u) == 0 && capacity == CARRIER_SIZE);
    }
    CHECK(od_store_inventory_app_open(binding(OD_STORE_NORDIC_CARRIER_ID), 1u) == OD_ERR_STORE_STALE);
    CHECK(u5_reads != 0u && !rail_on && clean());

    CASE("once it stops answering, neither capacity nor identity is reported");
    u5_present = false;
    CHECK(snap(OD_STORE_NORDIC_CARRIER_ID, &c) == 0u && c.state == OD_STORE_STATE_UNKNOWN);
    CHECK(c.region_bytes == 0u && c.erase_bytes == 0u);
    CHECK(!od_store_nordic_identity(OD_STORE_NORDIC_CARRIER_ID, (uint8_t[3]){ 0 }, &(uint32_t){ 0 }));
    u5_present = true;
    od_carrier_nor_service();
    CHECK(od_carrier_nor_state() == OD_CARRIER_NOR_CLOSED && !rail_on && clean());
}

/* From before the mount: the registry build's mount never formats, whatever the module holds. */
static void mount_writes_nothing(void)
{
    static uint8_t mod_before[MODULE_SIZE];
    od_store_inventory_snapshot_t m;
    od_store_slot_t s[2];
    uint8_t jedec[3];
    uint32_t capacity = 0u;
    uint32_t d1;

    CASE("a boot with a changed display identity leaves the module untouched, INCOMPATIBLE");
    fresh_board(true);
    d1 = module_upload(1u, 0x5Au);
    module_unmount();
    memcpy(mod_before, mod_mem, sizeof mod_before);
    reset_counts();
    CHECK(!module_mount(IDENTITY ^ 0x10u, FRAME));
    CHECK(!od_store_status()->mounted && !mod_open && mod_dpd);
    CHECK(mod_mutations == 0u && memcmp(mod_before, mod_mem, sizeof mod_before) == 0);
    CHECK(snap(OD_STORE_NORDIC_MODULE_ID, &m) == 0u && m.state == OD_STORE_STATE_INCOMPATIBLE);
    CHECK(m.proof == 0u && m.slot_count == 0u && m.region_bytes == MODULE_SIZE);
    CHECK(m.erase_bytes == 4096u);
    CHECK(od_store_nordic_identity(OD_STORE_NORDIC_MODULE_ID, jedec, &capacity));
    CHECK(memcmp(jedec, mod_id, 3u) == 0 && capacity == MODULE_SIZE);
    CHECK(od_store_inventory_app_open(binding(OD_STORE_NORDIC_MODULE_ID), 1u) == OD_ERR_STORE_STALE);

    CASE("a changed frame size leaves it untouched too");
    CHECK(!module_mount(IDENTITY, FRAME * 2u));
    CHECK(snap(OD_STORE_NORDIC_MODULE_ID, &m) == 0u && m.state == OD_STORE_STATE_INCOMPATIBLE);
    CHECK(mod_mutations == 0u && memcmp(mod_before, mod_mem, sizeof mod_before) == 0);

    CASE("the original display mounts it again with its images intact");
    CHECK(module_mount(IDENTITY, FRAME));
    CHECK(snap(OD_STORE_NORDIC_MODULE_ID, &m) == 0u && m.state == OD_STORE_STATE_READ_ONLY);
    CHECK(list(OD_STORE_NORDIC_MODULE_ID, m.proof, 0u, 2u, s) == 0u);
    CHECK(s[1].state == OD_SLOT_VALID && s[1].digest == d1);
    CHECK(mod_mutations == 0u && memcmp(mod_before, mod_mem, sizeof mod_before) == 0);

    CASE("a foreign module is FOREIGN, an erased one UNKNOWN, and neither is formatted");
    module_unmount();
    mod_mem[0] = 0x42u;
    memcpy(mod_before, mod_mem, sizeof mod_before);
    CHECK(!module_mount(IDENTITY, FRAME));
    CHECK(snap(OD_STORE_NORDIC_MODULE_ID, &m) == 0u && m.state == OD_STORE_STATE_FOREIGN);
    CHECK(m.region_bytes == MODULE_SIZE);
    memset(mod_mem, 0xFF, sizeof mod_mem);
    memcpy(mod_before, mod_mem, sizeof mod_before);
    CHECK(!module_mount(IDENTITY, FRAME));
    CHECK(snap(OD_STORE_NORDIC_MODULE_ID, &m) == 0u && m.state == OD_STORE_STATE_UNKNOWN);
    CHECK(m.proof == 0u && m.region_bytes == MODULE_SIZE && m.erase_bytes == 4096u);
    CHECK(mod_mutations == 0u && memcmp(mod_before, mod_mem, sizeof mod_before) == 0);
    CHECK(u5_commands == 0u && clean());

    CASE("a module whose prefix cannot be read: UNKNOWN, no capacity, no identity");
    mod_fail_reads = true;
    CHECK(!module_mount(IDENTITY, FRAME));
    mod_fail_reads = false;
    CHECK(snap(OD_STORE_NORDIC_MODULE_ID, &m) == 0u && m.state == OD_STORE_STATE_UNKNOWN);
    CHECK(m.region_bytes == 0u && m.erase_bytes == 0u);
    CHECK(!od_store_nordic_identity(OD_STORE_NORDIC_MODULE_ID, jedec, &capacity));
    CHECK(mod_mutations == 0u);

    CASE("no answer from the module: UNKNOWN, no capacity, no identity");
    memcpy(mod_id, (const uint8_t[]){ 0xFFu, 0xFFu, 0xFFu }, 3u);
    CHECK(!module_mount(IDENTITY, FRAME));
    CHECK(snap(OD_STORE_NORDIC_MODULE_ID, &m) == 0u && m.state == OD_STORE_STATE_UNKNOWN);
    CHECK(m.region_bytes == 0u && m.erase_bytes == 0u);
    CHECK(!od_store_nordic_identity(OD_STORE_NORDIC_MODULE_ID, jedec, &capacity));
    memcpy(mod_id, (const uint8_t[]){ 0x85u, 0x60u, 0x15u }, 3u);
    module_format(IDENTITY);
    CHECK(module_mount(IDENTITY, FRAME));
}

static void absent_carrier_is_isolated(void)
{
    od_store_inventory_snapshot_t m, c;
    od_store_slot_t s[2];
    uint32_t d0;

    CASE("no EN04 in the config: ABSENT, no pin, no rail, the module untouched");
    fresh_board(false);
    d0 = module_upload(0u, 0x44u);
    reset_counts();
    CHECK(snap(OD_STORE_NORDIC_CARRIER_ID, &c) == 0u);
    CHECK(c.state == OD_STORE_STATE_ABSENT && c.location == OD_STORE_LOCATION_CARRIER);
    CHECK(c.proof == 0u && c.region_bytes == 0u && c.slot_count == 0u);
    CHECK(od_store_inventory_app_open(binding(OD_STORE_NORDIC_CARRIER_ID), 1u) == OD_ERR_STORE_STALE);
    CHECK(rail_rises == 0u && u5_commands == 0u && v_unadmitted == 0u);
    CHECK(snap(OD_STORE_NORDIC_MODULE_ID, &m) == 0u && m.state == OD_STORE_STATE_READ_ONLY);
    CHECK(list(OD_STORE_NORDIC_MODULE_ID, m.proof, 0u, 1u, s) == 0u && s[0].digest == d0);
    CHECK(od_store_registry_legacy(od_store_inventory_app_registry())->id ==
          OD_STORE_NORDIC_MODULE_ID);

    CASE("U5 not answering: UNKNOWN, no proof, nothing but restore commands");
    fresh_board(true);
    u5_present = false;
    CHECK(snap(OD_STORE_NORDIC_CARRIER_ID, &c) == 0u && c.state == OD_STORE_STATE_UNKNOWN);
    CHECK(c.proof == 0u);
    CHECK(od_carrier_nor_state() == OD_CARRIER_NOR_IN_RECOVERY);
    CASE("while U5 recovers its rail stays up, INFO is BUSY, the module still lists");
    CHECK(snap(OD_STORE_NORDIC_CARRIER_ID, &c) == OD_ERR_STORE_BUSY);
    CHECK(!od_carrier_nor_close() && rail_on);   /* what deep sleep checks before hibernating */
    CHECK(snap(OD_STORE_NORDIC_MODULE_ID, &m) == 0u);
    CHECK(list(OD_STORE_NORDIC_MODULE_ID, m.proof, 0u, 1u, s) == 0u);
    CHECK(u5_mutations == 0u && mod_mutations == 0u && mod_foreign_opens == 0u);
    u5_present = true;
    od_carrier_nor_service();
    CHECK(od_carrier_nor_state() == OD_CARRIER_NOR_CLOSED && !rail_on);
    CHECK(snap(OD_STORE_NORDIC_CARRIER_ID, &c) == 0u && c.state == OD_STORE_STATE_READ_ONLY);

    CASE("a part of another size is not the approved region: UNKNOWN, no read");
    fresh_board(true);
    u5_id[2] = 0x15u;
    CHECK(snap(OD_STORE_NORDIC_CARRIER_ID, &c) == 0u && c.state == OD_STORE_STATE_UNKNOWN);
    CHECK(c.proof == 0u && c.region_bytes == 0u && u5_reads == 0u && !rail_on && clean());
    CHECK(!od_store_nordic_identity(OD_STORE_NORDIC_CARRIER_ID, (uint8_t[3]){ 0 }, &(uint32_t){ 0 }));

    CASE("no display layout: the carrier is not opened");
    fresh_board(true);
    od_store_nordic_reload(0u, 0u);
    CHECK(snap(OD_STORE_NORDIC_CARRIER_ID, &c) == 0u && c.state == OD_STORE_STATE_UNKNOWN);
    CHECK(u5_commands == 0u && rail_rises == 0u);
}

static void independent_sleep(void)
{
    od_store_inventory_snapshot_t m, c;
    od_store_slot_t s[2];

    CASE("the module wakes and sleeps without touching the carrier's pins or the rail");
    fresh_board(true);
    CHECK(snap(OD_STORE_NORDIC_MODULE_ID, &m) == 0u);
    CHECK(snap(OD_STORE_NORDIC_CARRIER_ID, &c) == 0u);
    reset_counts();
    CHECK(list(OD_STORE_NORDIC_MODULE_ID, m.proof, 0u, 2u, s) == 0u);
    CHECK(mod_dpd && u5_commands == 0u && rail_rises == 0u && carrier_parked());

    CASE("the carrier's session leaves the module asleep");
    CHECK(mod_dpd);
    CHECK(list(OD_STORE_NORDIC_CARRIER_ID, c.proof, 0u, 2u, s) == 0u);
    CHECK(mod_dpd && !mod_awake && !mod_open);
    CHECK(u5_last == 0xB9u && !rail_on && carrier_parked() && clean());

    CASE("with the display holding the rail, U5 still gets B9 and its pins parked; the rail stays");
    CHECK(od_rail_acquire(OD_RAIL_DISPLAY, RAIL));
    now_us += 900000u;
    reset_counts();
    CHECK(list(OD_STORE_NORDIC_CARRIER_ID, c.proof, 0u, 2u, s) == 0u);
    CHECK(rail_on && rail_rises == 0u && u5_dpd && carrier_parked());
    CHECK(display_parks == 0u && mod_dpd && clean());

    CASE("a display-only rail cycle keeps the soldered part's proof; it is re-read on open");
    od_rail_release(OD_RAIL_DISPLAY, RAIL);
    CHECK(!rail_on);
    CHECK(od_rail_acquire(OD_RAIL_DISPLAY, RAIL));
    od_rail_release(OD_RAIL_DISPLAY, RAIL);
    reset_counts();
    CHECK(list(OD_STORE_NORDIC_CARRIER_ID, c.proof, 0u, 2u, s) == 0u);
    CHECK(rail_rises == 1u && u5_reads >= 3u && !rail_on && clean());

    CASE("the module mid-upload refuses inventory as BUSY and the carrier still lists");
    od_flash_store_wake();
    CHECK(od_imgstore_begin(4u, 296u, 152u, 1u, 1u, FRAME));
    CHECK(od_store_inventory_app_open(binding(OD_STORE_NORDIC_MODULE_ID), m.proof) ==
          OD_ERR_STORE_BUSY);
    CHECK(list(OD_STORE_NORDIC_CARRIER_ID, c.proof, 0u, 2u, s) == 0u);
    CHECK(mod_awake && mod_open);
    od_imgstore_abort();
    od_flash_store_sleep();
}

static void proofs_retire(void)
{
    od_store_inventory_snapshot_t m, c, c2;
    od_store_slot_t s[1];
    unsigned before;

    CASE("a carrier whose layout bytes changed between sessions is STALE, then re-proven anew");
    fresh_board(true);
    CHECK(snap(OD_STORE_NORDIC_CARRIER_ID, &c) == 0u && c.proof != 0u);
    u5_mem[13] ^= 0x01u;
    CHECK(od_store_inventory_app_open(binding(OD_STORE_NORDIC_CARRIER_ID), c.proof) ==
          OD_ERR_STORE_STALE);
    CHECK(!rail_on && carrier_parked() && od_carrier_nor_state() == OD_CARRIER_NOR_CLOSED);
    u5_mem[13] ^= 0x01u;
    CHECK(snap(OD_STORE_NORDIC_CARRIER_ID, &c2) == 0u && c2.proof != 0u && c2.proof != c.proof);
    CHECK(od_store_inventory_app_open(binding(OD_STORE_NORDIC_CARRIER_ID), c.proof) ==
          OD_ERR_STORE_STALE);

    CASE("a different JEDEC at the same location is STALE");
    u5_id[1] = 0x60u;
    CHECK(od_store_inventory_app_open(binding(OD_STORE_NORDIC_CARRIER_ID), c2.proof) ==
          OD_ERR_STORE_STALE);
    u5_id[1] = 0x40u;
    CHECK(!rail_on && clean());

    CASE("a carrier that stops answering at open is STALE, not read");
    CHECK(snap(OD_STORE_NORDIC_CARRIER_ID, &c) == 0u);
    u5_present = false;
    CHECK(od_store_inventory_app_open(binding(OD_STORE_NORDIC_CARRIER_ID), c.proof) ==
          OD_ERR_STORE_STALE);
    u5_present = true;
    od_carrier_nor_service();
    CHECK(od_carrier_nor_state() == OD_CARRIER_NOR_CLOSED);
    CHECK(snap(OD_STORE_NORDIC_CARRIER_ID, &c2) == 0u && c2.proof != 0u && c2.proof != c.proof);

    CASE("a config reload retires both proofs and every issued binding");
    CHECK(snap(OD_STORE_NORDIC_MODULE_ID, &m) == 0u);
    CHECK(snap(OD_STORE_NORDIC_CARRIER_ID, &c) == 0u);
    before = invalidations;
    CHECK(module_mount(IDENTITY, FRAME));
    CHECK(invalidations == before + 1u);
    CHECK(od_store_inventory_app_open(binding(OD_STORE_NORDIC_MODULE_ID), m.proof) ==
          OD_ERR_STORE_STALE);
    CHECK(od_store_inventory_app_open(binding(OD_STORE_NORDIC_CARRIER_ID), c.proof) ==
          OD_ERR_STORE_STALE);
    CHECK(snap(OD_STORE_NORDIC_MODULE_ID, &c2) == 0u && c2.proof != m.proof && c2.proof != 0u);

    CASE("dropping the EN04 from the config retires the carrier");
    CHECK(snap(OD_STORE_NORDIC_CARRIER_ID, &c) == 0u && c.proof != 0u);
    declare_en04(false);
    CHECK(snap(OD_STORE_NORDIC_CARRIER_ID, &c2) == 0u && c2.state == OD_STORE_STATE_ABSENT);
    declare_en04(true);
    CHECK(od_store_inventory_app_open(binding(OD_STORE_NORDIC_CARRIER_ID), c.proof) ==
          OD_ERR_STORE_STALE);

    CASE("an unmounted module is UNKNOWN even before the reload hook runs");
    CHECK(snap(OD_STORE_NORDIC_MODULE_ID, &m) == 0u && m.proof != 0u);
    od_flash_store_wake();
    od_imgstore_unmount();
    mod_awake = false;
    CHECK(snap(OD_STORE_NORDIC_MODULE_ID, &c2) == 0u && c2.state == OD_STORE_STATE_UNKNOWN);
    CHECK(module_mount(IDENTITY, FRAME));

    CASE("an erased module is UNKNOWN until it is mounted again");
    CHECK(module_mount(IDENTITY, FRAME));
    CHECK(snap(OD_STORE_NORDIC_MODULE_ID, &m) == 0u && m.proof != 0u);
    od_flash_store_wake();
    od_imgstore_unmount();
    mod_awake = false;
    od_store_nordic_reload(0u, 0u);
    CHECK(snap(OD_STORE_NORDIC_MODULE_ID, &c2) == 0u && c2.state == OD_STORE_STATE_UNKNOWN);
    CHECK(c2.proof == 0u);
    CHECK(od_store_inventory_app_open(binding(OD_STORE_NORDIC_MODULE_ID), m.proof) ==
          OD_ERR_STORE_STALE);
    CHECK(module_mount(IDENTITY, FRAME));

    CASE("one store open at a time");
    CHECK(snap(OD_STORE_NORDIC_MODULE_ID, &m) == 0u);
    CHECK(snap(OD_STORE_NORDIC_CARRIER_ID, &c) == 0u);
    CHECK(od_store_inventory_app_open(binding(OD_STORE_NORDIC_MODULE_ID), m.proof) == 0u);
    CHECK(od_store_inventory_app_open(binding(OD_STORE_NORDIC_CARRIER_ID), c.proof) ==
          OD_ERR_STORE_BUSY);
    CHECK(od_store_inventory_app_slot(0u, s));
    CHECK(od_store_inventory_app_close() == 0u);
    CHECK(!od_store_inventory_app_slot(0u, s));
}

static void busy_parts(void)
{
    od_store_inventory_snapshot_t c, c2;
    od_store_slot_t s[1];
    uint8_t b[4];

    CASE("U5 busy at the end of a listing: IO, the rail held in recovery, the proof retired");
    fresh_board(true);
    CHECK(snap(OD_STORE_NORDIC_CARRIER_ID, &c) == 0u && c.proof != 0u);
    CHECK(od_store_inventory_app_open(binding(OD_STORE_NORDIC_CARRIER_ID), c.proof) == 0u);
    u5_busy = true;
    CHECK(!od_store_inventory_app_slot(0u, s));
    CHECK(!od_carrier_nor_read(0u, b, sizeof b));
    CHECK(od_store_inventory_app_close() == OD_ERR_STORE_IO);
    CHECK(od_carrier_nor_state() == OD_CARRIER_NOR_IN_RECOVERY && rail_on);
    CHECK(snap(OD_STORE_NORDIC_CARRIER_ID, &c2) == OD_ERR_STORE_BUSY);
    u5_busy = false;
    CHECK(!od_carrier_nor_read(0u, b, sizeof b));
    od_carrier_nor_service();
    CHECK(od_carrier_nor_state() == OD_CARRIER_NOR_CLOSED && !rail_on);
    CHECK(od_store_inventory_app_open(binding(OD_STORE_NORDIC_CARRIER_ID), c.proof) ==
          OD_ERR_STORE_STALE);
    CHECK(snap(OD_STORE_NORDIC_CARRIER_ID, &c2) == 0u && c2.proof != 0u && c2.proof != c.proof);
    CHECK(clean());

    CASE("a module part other than the approved 2 MiB gives no proof and no capacity");
    mod_id[2] = 0x16u;
    CHECK(!module_mount(IDENTITY, FRAME));
    CHECK(snap(OD_STORE_NORDIC_MODULE_ID, &c) == 0u && c.state == OD_STORE_STATE_UNKNOWN);
    CHECK(c.proof == 0u && c.region_bytes == 0u && mod_mutations == 0u);
    mod_id[2] = 0x15u;
    CHECK(module_mount(IDENTITY, FRAME));
    CHECK(snap(OD_STORE_NORDIC_MODULE_ID, &c) == 0u && c.state == OD_STORE_STATE_READ_ONLY);
}

static void carrier_read_guards(void)
{
    uint8_t b[4];

    CASE("od_carrier_nor_read: only in an open, restored session, within the part");
    fresh_board(true);
    CHECK(!od_carrier_nor_read(0u, b, sizeof b));
    CHECK(od_carrier_nor_open() == OD_CARRIER_NOR_OK);
    CHECK(od_carrier_nor_read(0u, b, sizeof b) && memcmp(b, u5_mem, sizeof b) == 0);
    CHECK(od_carrier_nor_read(CARRIER_SIZE - 4u, b, sizeof b));
    CHECK(!od_carrier_nor_read(CARRIER_SIZE - 3u, b, sizeof b));
    CHECK(!od_carrier_nor_read(CARRIER_SIZE, b, 1u));
    CHECK(!od_carrier_nor_read(0u, b, 0u));
    CHECK(!od_carrier_nor_read(0u, NULL, 1u));
    od_carrier_nor_request_abort();
    reset_counts();
    CHECK(!od_carrier_nor_read(0u, b, sizeof b) && u5_commands == 0u);
    od_carrier_nor_service();
    CHECK(od_carrier_nor_state() == OD_CARRIER_NOR_CLOSED && !rail_on && clean());
}

int main(void)
{
    registry_shape();
    identities_and_capacities();
    slot_lists();
    discovery_writes_nothing();
    mount_writes_nothing();
    absent_carrier_is_isolated();
    independent_sleep();
    proofs_retire();
    busy_parts();
    carrier_read_guards();
    return OD_CHECK_REPORT("nordic_store_registry");
}
