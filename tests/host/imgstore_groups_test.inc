/* Simulated ownership adapter over the same NOR and production driver as ordinary slots. */
enum { GROUP_FRAME = 517, GROUP_PASSES = 3, GROUP_BYTES = GROUP_FRAME * GROUP_PASSES };
static uint8_t group_data[GROUP_FRAME * OD_IMGSTORE_GROUP_MAX_PASSES];
static bool raw_owned, raw_busy;
static od_raw_media_t raw_media;

bool od_raw_app_acquire(void)
{
    if (raw_owned || raw_busy) return false;
    raw_owned = true;
    return true;
}

void od_raw_app_release(void)
{
    CHECK(raw_owned);
    raw_owned = false;
}

od_raw_media_t od_raw_app_probe(void)
{
    CHECK(raw_owned);
    return s_dead ? (od_raw_media_t){0} : raw_media;
}

static bool raw_range(uint32_t address, size_t length)
{
    CHECK(raw_owned);
    return raw_owned && address >= raw_media.start &&
           address - raw_media.start <= raw_media.length &&
           length <= raw_media.length - (address - raw_media.start);
}

bool od_raw_app_read(uint32_t address, od_mut_span_t bytes)
{
    return raw_range(address, bytes.n) &&
           od_flash_nor_read(address - raw_media.start, bytes.p, (uint32_t)bytes.n);
}

bool od_raw_app_erase_sector(uint32_t address)
{
    return raw_range(address, OD_NOR_SECTOR_SIZE) &&
           od_flash_nor_erase_sector_sync(address - raw_media.start, 400u);
}

bool od_raw_app_program_page(uint32_t address, od_span_t bytes)
{
    return raw_range(address, bytes.n) &&
           od_flash_nor_program_page_sync(address - raw_media.start, bytes.p, (uint32_t)bytes.n, 20u);
}

#if OD_HOST_GUARDED_UPLOAD
static void upload_service(void);
#endif

void od_raw_app_service(void)
{
    CHECK(raw_owned);
#if OD_HOST_GUARDED_UPLOAD
    upload_service();
#endif
}

static uint32_t group_slot_address(uint8_t index)
{
    return OD_NOR_SECTOR_SIZE + index * od_imgstore_status()->slot_stride;
}

static bool sim_erased(uint32_t address, uint32_t size)
{
    for (uint32_t i = 0; i < size; ++i) {
        if (s_mem[address + i] != 0xffu) return false;
    }
    return true;
}

static void sim_reset_group_adapter(void)
{
    CHECK(!raw_owned);
    raw_busy = false;
    raw_media = (od_raw_media_t){
        .proof = OD_RAW_MEDIA_IDENTIFIED,
        .board = { 1u }, .serial = { 2u }, .medium = 3u,
        .start = OD_NOR_SECTOR_SIZE, .length = s_size,
        .capacity = s_size + OD_NOR_SECTOR_SIZE, .continuity = 1u,
    };
}

static void group_setup(void)
{
    sim_power_on(64u * 1024u, 0x10u);
    CHECK(od_imgstore_mount(&PINS, GEOM, PAYLOAD_MAX));
}

static od_imgstore_group_t group_description(uint8_t seed)
{
    pattern(group_data, GROUP_BYTES, seed);
    return (od_imgstore_group_t){
        .frame_bytes = GROUP_FRAME, .digest = od_imgstore_crc32(0u, group_data, GROUP_BYTES),
        .key = 0x89121471u, .width = 88u, .height = 47u,
        .head = 1u, .mode = 1u, .passes = GROUP_PASSES, .scheme = 0u,
    };
}

static bool same_group(const od_imgstore_group_t *a, const od_imgstore_group_t *b)
{
    return a->frame_bytes == b->frame_bytes && a->digest == b->digest && a->key == b->key &&
           a->width == b->width && a->height == b->height && a->head == b->head &&
           a->mode == b->mode && a->passes == b->passes && a->scheme == b->scheme;
}

static bool group_scan(uint32_t lease, const uint8_t *expected, uint32_t total)
{
    uint8_t buffer[129];
    uint32_t read = 0u;
    for (;;) {
        od_imgstore_group_chunk_t chunk = {0};
        const od_imgstore_group_step_t step =
            od_imgstore_group_next(lease, od_mut_span_make(buffer, sizeof buffer), &chunk);
        if (step == OD_IMGSTORE_GROUP_DONE) return read == total;
        if (step != OD_IMGSTORE_GROUP_CHUNK) return false;
        const uint32_t left_in_pass = GROUP_FRAME - read % GROUP_FRAME;
        CHECK(chunk.offset == read && chunk.pass == read / GROUP_FRAME);
        CHECK(chunk.bytes.p == buffer && chunk.bytes.n > 0u &&
              chunk.bytes.n <= left_in_pass && chunk.bytes.n <= sizeof buffer);
        if (chunk.bytes.n == 0u || chunk.bytes.n > total - read) return false;
        CHECK(chunk.pass_end == (chunk.bytes.n == left_in_pass));
        if (expected != NULL) CHECK(memcmp(chunk.bytes.p, expected + read, chunk.bytes.n) == 0);
        if (!od_imgstore_group_accept(lease, true)) return false;
        read += (uint32_t)chunk.bytes.n;
    }
}

static od_imgstore_group_result_t group_finish(uint32_t lease)
{
    uint8_t scratch[137];
    return od_imgstore_group_finish(lease, od_mut_span_make(scratch, sizeof scratch));
}

static bool write_group(const od_imgstore_group_t *group)
{
    uint32_t lease = 0u;
    const uint32_t size = group->passes * group->frame_bytes;
    if (!od_imgstore_group_begin(group, &lease)) return false;
    const bool committed = od_imgstore_group_write(lease, od_span_make(group_data, size)) &&
                           od_imgstore_group_verify_begin(lease) &&
                           group_scan(lease, group_data, size) &&
                           group_finish(lease) == OD_IMGSTORE_GROUP_COMMITTED;
    od_imgstore_group_abort(lease);
    return committed;
}

static bool group_replays(const od_imgstore_group_t *group, const uint8_t *data)
{
    uint32_t lease = 0u;
    if (!od_imgstore_group_replay_begin(group, &lease)) return false;
    const uint32_t size = group->passes * group->frame_bytes;
    const bool ok = group_scan(lease, data, size) && od_imgstore_group_replay_start(lease) &&
                    group_scan(lease, data, size);
    od_imgstore_group_abort(lease);
    return ok;
}

static uint32_t group_read32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void group_put32(uint8_t *p, uint32_t value)
{
    for (unsigned i = 0; i < 4; ++i) p[i] = (uint8_t)(value >> (i * 8u));
}

static void check_group_header(const od_imgstore_group_t *group, unsigned pass)
{
    const uint32_t address = group_slot_address((uint8_t)(group->head + pass));
    const uint8_t *h = s_mem + address;
    CHECK(memcmp(h, "ODM1", 4u) == 0);
    CHECK(h[4] == 0xfcu && h[5] == group->scheme && h[6] == group->passes && h[7] == pass);
    CHECK((h[8] | h[9] << 8) == group->width && (h[10] | h[11] << 8) == group->height);
    CHECK(group_read32(h + 12u) == group->frame_bytes);
    CHECK(group_read32(h + 16u) == group->digest && group_read32(h + 20u) == group->key);
    CHECK(h[24] == group->head && h[25] == group->mode && h[26] == 0u && h[27] == 0u);
    CHECK(group_read32(h + 28u) == od_imgstore_crc32(0u, h, 28u));
    CHECK(sim_erased(address + 32u, HDR - 32u));
    CHECK(memcmp(h + HDR, group_data + pass * GROUP_FRAME, GROUP_FRAME) == 0);
    for (uint32_t i = 0; i < HDR + GROUP_FRAME; ++i) CHECK(s_prog[address + i] <= 1u);
}

static void check_group_exclusive(uint32_t lease)
{
    od_imgstore_slot_t slot;
    uint8_t byte;
    const unsigned before = s_ops;
    const unsigned commands = s_non_read_commands;
    CHECK(!od_imgstore_slot(0u, &slot));
    CHECK(!od_imgstore_read(0u, 0u, &byte, 1u));
    CHECK(od_imgstore_inspect(&PINS, GEOM, PAYLOAD_MAX) == OD_IMGSTORE_INSPECT_BUSY);
    od_imgstore_unmount();
    od_imgstore_group_abort(lease + 1u);
    CHECK(raw_owned && od_imgstore_status()->mounted && s_ops == before &&
          s_non_read_commands == commands);
}

static void test_groups_layout(void)
{
    CASE("an existing v2 store remounts without changing geometry or ordinary images");
    group_setup();
    CHECK(put_image(0u, 3u, 713u, 41u, NULL));
    const uint8_t count = od_imgstore_status()->slot_count;
    const uint32_t stride = od_imgstore_status()->slot_stride;
    uint8_t superblock[32];
    memcpy(superblock, s_mem, sizeof superblock);
    od_imgstore_unmount();
    s_ops = 0u;
    CHECK(od_imgstore_mount(&PINS, GEOM, PAYLOAD_MAX));
    CHECK(s_ops == 0u && image_is(0u, 3u, 713u));
    CHECK(count == od_imgstore_status()->slot_count && stride == od_imgstore_status()->slot_stride);
    CHECK(memcmp(superblock, s_mem, sizeof superblock) == 0);

    CASE("a torn ODSL prefix keeps the legacy FREE projection and can be overwritten");
    const uint8_t last = count - 1u;
    uint8_t *const last_header = s_mem + group_slot_address(last);
    last_header[0] = 0x4fu;
    last_header[1] = 0x44u;
    od_imgstore_slot_t torn = {0};
    CHECK(od_imgstore_slot(last, &torn) && torn.state == OD_SLOT_FREE && torn.digest == 0u);
    CHECK(put_image(last, 6u, 91u, 31u, NULL) && image_is(last, 6u, 91u));
    s_ops = 0u;

    CASE("START erases only the head; one write spanning two boundaries stages all passes");
    const od_imgstore_group_t group = group_description(0x47u);
    const uint32_t head = group_slot_address(group.head);
    const uint32_t tail = group_slot_address(group.head + 1u);
    uint32_t lease = 0u;
    CHECK(od_imgstore_group_begin(&group, &lease) && raw_owned && od_imgstore_storing());
    check_group_exclusive(lease);
    CHECK(s_ops == 2u && s_mutations[0].op == SIM_ERASE && s_mutations[0].address == head);
    CHECK(s_mutations[1].op == SIM_ERASE && s_mutations[1].address == head + OD_NOR_SECTOR_SIZE);
    CHECK(od_imgstore_group_write(lease, od_span_make(group_data, 3u)));
    CHECK(s_ops == 3u && s_mutations[2].op == SIM_PROGRAM && s_mutations[2].address == head + HDR);
    CHECK(od_imgstore_group_write(lease, od_span_make(group_data + 3u, GROUP_BYTES - 3u)));
    for (unsigned i = 0; i < group.passes; ++i) {
        CHECK(sim_erased(group_slot_address((uint8_t)(group.head + i)), HDR));
    }
    unsigned tail_start = 0u;
    while (tail_start < s_ops && s_mutations[tail_start].address != tail) ++tail_start;
    CHECK(tail_start + 2u < s_ops && s_mutations[tail_start].op == SIM_ERASE &&
          s_mutations[tail_start + 1u].op == SIM_ERASE &&
          s_mutations[tail_start + 1u].address == tail + OD_NOR_SECTOR_SIZE &&
          s_mutations[tail_start + 2u].op == SIM_PROGRAM &&
          s_mutations[tail_start + 2u].address == tail + HDR);

    CASE("exact END rereads the data, publishes tails in order and writes the head once last");
    const unsigned before = s_ops;
    s_read_start = head + HDR;
    s_read_end = s_read_start + GROUP_FRAME;
    CHECK(od_imgstore_group_verify_begin(lease));
    CHECK(group_scan(lease, group_data, GROUP_BYTES) && s_read_bytes == GROUP_FRAME);
    CHECK(s_ops == before);
    CHECK(group_finish(lease) == OD_IMGSTORE_GROUP_COMMITTED);
    CHECK(!raw_owned && !od_imgstore_storing());
    CHECK(s_ops == before + group.passes && s_read_bytes >= 2u * GROUP_FRAME);
    for (uint8_t i = 0; i < group.passes; ++i) {
        const uint8_t j = (uint8_t)((i + 1u) % group.passes);
        CHECK(s_mutations[before + i].op == SIM_PROGRAM &&
              s_mutations[before + i].address == group_slot_address(group.head + j) &&
              s_mutations[before + i].length <= HDR);
        check_group_header(&group, j);
        od_imgstore_group_t observed = {0};
        CHECK(od_imgstore_group_inspect(group.head + j, &observed) ==
              (j == 0u ? OD_IMGSTORE_GROUP_HEAD : OD_IMGSTORE_GROUP_MEMBER));
        CHECK(same_group(&group, &observed));
    }
    CHECK(s_wrapped == 0u && s_unaligned_erase == 0u && image_is(0u, 3u, 713u));

    CASE("reserved tails refuse ordinary replay, overwrite and individual erase");
    uint8_t data[1];
    const unsigned after = s_ops;
    for (uint8_t j = 0; j < group.passes; ++j) {
        od_imgstore_slot_t projected = {0};
        CHECK(od_imgstore_slot(group.head + j, &projected));
        CHECK(projected.state == (j == 0u ? OD_SLOT_BAD : 0xf8u));
        CHECK(!od_imgstore_read(group.head + j, 0u, data, sizeof data));
        CHECK(!od_imgstore_begin(group.head + j, 1u, 1u, 0u, 1u, 1u));
        if (j != 0u) CHECK(!od_imgstore_erase(group.head + j));
    }
    CHECK(s_ops == after && group_replays(&group, group_data));
    CHECK(od_imgstore_erase(group.head));
    CHECK(sim_erased(head, stride) && s_ops == after + stride / OD_NOR_SECTOR_SIZE);
    CHECK(od_imgstore_group_inspect(group.head + 1u, NULL) == OD_IMGSTORE_GROUP_ORPHAN);
    od_imgstore_slot_t orphan = {0};
    CHECK(od_imgstore_slot(group.head + 1u, &orphan) &&
          orphan.state == OD_SLOT_WRITING && orphan.digest == UINT32_MAX);
    CHECK(od_imgstore_erase(group.head + 1u));
    CHECK(od_imgstore_group_inspect(group.head + 2u, NULL) == OD_IMGSTORE_GROUP_ORPHAN);
    CHECK(image_is(0u, 3u, 713u));
    od_imgstore_unmount();
}

static void test_groups_admission(void)
{
    group_setup();
    od_imgstore_group_t group = group_description(0x29u);
    uint32_t lease = 0u;

    CASE("qualification, geometry, overlap and read faults cannot erase a destination");
    CHECK(put_image(group.head + 1u, 2u, 19u, 19u, NULL));
    unsigned before = s_ops;
    CHECK(!od_imgstore_group_begin(&group, &lease));
    CHECK(s_ops == before && !raw_owned);
    CHECK(od_imgstore_erase(group.head + 1u));
    before = s_ops;
    for (unsigned fault = 0u; fault < 10u; ++fault) {
        od_imgstore_group_t invalid = group;
        switch (fault) {
        case 0: invalid.head = od_imgstore_status()->slot_count; break;
        case 1: invalid.head = od_imgstore_status()->slot_count - 1u; break;
        case 2: invalid.passes = 1u; break;
        case 3: invalid.passes = 9u; break;
        case 4: invalid.frame_bytes = od_imgstore_status()->slot_stride - HDR + 1u; break;
        case 5: invalid.frame_bytes = 0u; break;
        case 6: raw_busy = true; break;
        case 7: raw_media.proof = OD_RAW_MEDIA_ORDINARY_ONLY; break;
        case 8: raw_media.length -= OD_NOR_SECTOR_SIZE; break;
        case 9: s_read_error_addr = group_slot_address(group.head + 1u); break;
        }
        CHECK(!od_imgstore_group_begin(&invalid, &lease));
        CHECK(s_ops == before && !raw_owned);
        raw_busy = false;
        raw_media.proof = OD_RAW_MEDIA_IDENTIFIED;
        raw_media.length = s_size;
        s_read_error_addr = UINT32_MAX;
    }

    CASE("an exact replacement is allowed; shifted groups and different pass counts are refused");
    CHECK(write_group(&group));
    before = s_ops;
    ++group.head;
    CHECK(!od_imgstore_group_begin(&group, &lease) && s_ops == before && !raw_owned);
    --group.head;
    --group.passes;
    CHECK(!od_imgstore_group_begin(&group, &lease) && s_ops == before && !raw_owned);
    ++group.passes;
    CHECK(od_imgstore_group_begin(&group, &lease));
    od_imgstore_group_abort(lease);
    CHECK(!raw_owned && od_imgstore_group_inspect(group.head + 1u, NULL) == OD_IMGSTORE_GROUP_ORPHAN);
    uint32_t replacement_lease = 0u;
    CHECK(od_imgstore_group_begin(&group, &replacement_lease) && replacement_lease != lease);
    CHECK(!od_imgstore_group_write(lease, od_span_make(group_data, GROUP_BYTES)));
    od_imgstore_group_abort(lease);
    CHECK(raw_owned && od_imgstore_storing());
    od_imgstore_group_abort(replacement_lease);
    CHECK(write_group(&group));
    od_imgstore_unmount();
}

static void test_groups_extent_limits(void)
{
    CASE("eight contiguous passes can end in the last physical slot without aliasing");
    sim_power_on(128u * 1024u, 0x11u);
    CHECK(od_imgstore_mount(&PINS, GEOM, PAYLOAD_MAX));
    od_imgstore_group_t group = group_description(0x71u);
    group.passes = OD_IMGSTORE_GROUP_MAX_PASSES;
    group.head = od_imgstore_status()->slot_count - group.passes;
    pattern(group_data, sizeof group_data, 0x81u);
    group.digest = od_imgstore_crc32(0u, group_data, sizeof group_data);
    CHECK(write_group(&group));
    CHECK(group_replays(&group, group_data));
    for (unsigned j = 0; j < group.passes; ++j) check_group_header(&group, j);
    CHECK(od_imgstore_group_inspect(od_imgstore_status()->slot_count, NULL) == OD_IMGSTORE_GROUP_IO);

    CASE("exactly one stride of data fits the minimum two-pass geometry");
    group.head = 0u;
    group.passes = 2u;
    group.frame_bytes = od_imgstore_status()->slot_stride - HDR;
    uint32_t lease = 0u;
    CHECK(od_imgstore_group_begin(&group, &lease));
    od_imgstore_group_abort(lease);
    ++group.frame_bytes;
    CHECK(!od_imgstore_group_begin(&group, &lease) && !raw_owned);
    od_imgstore_unmount();
}

static void test_groups_write_faults(void)
{
    for (unsigned fault = 0u; fault < 9u; ++fault) {
        CASE("a short or corrupt write, I/O fault, rejected pixel or corrupted publication never commits");
        group_setup();
        od_imgstore_group_t group = group_description(0x35u);
        if (fault == 7u) group.digest ^= 1u;
        const uint32_t head = group_slot_address(group.head);
        const uint32_t tail = group_slot_address(group.head + 1u);
        uint32_t lease = 0u;
        CHECK(od_imgstore_group_begin(&group, &lease));
        if (fault == 4u) s_erase_defect_addr = tail;
        const uint32_t length = fault == 0u ? GROUP_BYTES - 1u : GROUP_BYTES;
        const bool written = od_imgstore_group_write(lease, od_span_make(group_data, length));
        CHECK(written == (fault != 4u));
        if (fault == 1u) s_mem[tail + HDR + 7u] ^= 1u;
        if (fault == 2u) s_read_error_addr = tail + HDR + 7u;
        if (fault == 5u) {
            s_fault_on_program = head;
            s_corrupt_address = tail + HDR + 7u;
        }
        if (fault == 6u) ++raw_media.continuity;
        if (fault == 8u) {
            s_fault_on_program = head;
            s_delayed_read_error = tail + HDR + 7u;
        }
        const unsigned before_verify = s_ops;
        const bool verify = written && od_imgstore_group_verify_begin(lease);
        bool valid = false;
        if (fault == 3u && verify) {
            uint8_t scratch[31];
            od_imgstore_group_chunk_t chunk = {0};
            uint32_t consumed = 0u;
            od_imgstore_group_step_t step;
            while ((step = od_imgstore_group_next(lease, od_mut_span_make(scratch, sizeof scratch),
                                                  &chunk)) == OD_IMGSTORE_GROUP_CHUNK) {
                CHECK(od_imgstore_group_accept(lease, consumed != 0u));
                consumed += (uint32_t)chunk.bytes.n;
            }
            CHECK(consumed == GROUP_BYTES && step == OD_IMGSTORE_GROUP_ERROR);
        } else if (verify) {
            valid = group_scan(lease, NULL, GROUP_BYTES);
        }
        CHECK(valid == (fault == 5u || fault == 8u));
        CHECK(s_ops == before_verify && sim_erased(head, HDR));
        if (fault == 4u) CHECK(sim_erased(group_slot_address(group.head + 2u), HDR + GROUP_FRAME));
        if (fault == 5u) CHECK(group_finish(lease) == OD_IMGSTORE_GROUP_FAILED);
        if (fault == 8u) CHECK(group_finish(lease) == OD_IMGSTORE_GROUP_UNCERTAIN);
        od_imgstore_group_abort(lease);
        s_read_error_addr = UINT32_MAX;
        CHECK(!raw_owned);
        if (fault == 8u) {
            CHECK(od_imgstore_group_inspect(group.head, NULL) == OD_IMGSTORE_GROUP_HEAD);
            CHECK(group_replays(&group, group_data));
        } else {
            CHECK(od_imgstore_group_inspect(group.head, NULL) != OD_IMGSTORE_GROUP_HEAD);
        }
        od_imgstore_unmount();
    }
}

static void test_groups_malformed(void)
{
    CASE("invalid member headers and I/O failures never authorize draw or ordinary overwrite");
    group_setup();
    const od_imgstore_group_t group = group_description(0x58u);
    CHECK(write_group(&group));
    uint8_t *const tail = s_mem + group_slot_address(group.head + 1u);
    uint8_t header[HDR];
    memcpy(header, tail, sizeof header);
    const unsigned before = s_ops;
    for (unsigned fault = 0u; fault < 5u; ++fault) {
        switch (fault) {
        case 0: tail[28] ^= 1u; break;
        case 1: tail[6] = 1u; break;
        case 2: tail[24] = 255u; break;
        case 3: tail[7] = 0u; break;
        case 4: tail[25] ^= 1u; break;
        }
        if (fault != 0u) group_put32(tail + 28u, od_imgstore_crc32(0u, tail, 28u));
        CHECK(od_imgstore_group_inspect(group.head, NULL) == OD_IMGSTORE_GROUP_BAD);
        CHECK(!group_replays(&group, NULL));
        if (fault < 4u) {
            CHECK(od_imgstore_group_inspect(group.head + 1u, NULL) == OD_IMGSTORE_GROUP_BAD);
            CHECK(!od_imgstore_begin(group.head + 1u, 1u, 1u, 0u, 1u, 1u));
        }
        CHECK(s_ops == before);
        memcpy(tail, header, sizeof header);
    }
    if (HDR > 32u) {
        tail[HDR - 1u] = 0x5au;
        CHECK(od_imgstore_group_inspect(group.head, NULL) == OD_IMGSTORE_GROUP_BAD);
        memcpy(tail, header, sizeof header);
    }

    CASE("an unreadable member cannot be mistaken for a reusable orphan");
    s_read_error_addr = group_slot_address(group.head + 1u);
    CHECK(od_imgstore_group_inspect(group.head, NULL) == OD_IMGSTORE_GROUP_IO);
    CHECK(!od_imgstore_erase(group.head));
    CHECK(s_ops == before && !raw_owned);
    od_imgstore_unmount();
}

static void test_groups_replay(void)
{
    CASE("every replay rereads all payload, and a second-read pass fault withholds its final chunk");
    group_setup();
    const od_imgstore_group_t group = group_description(0xb2u);
    CHECK(write_group(&group));
    od_imgstore_group_t mismatched = group;
    ++mismatched.key;
    CHECK(!group_replays(&mismatched, NULL) && !raw_owned);
    const uint32_t head_payload = group_slot_address(group.head) + HDR;
    const uint32_t second_payload = group_slot_address(group.head + 1u) + HDR;
    s_read_start = head_payload;
    s_read_end = head_payload + GROUP_FRAME;
    CHECK(group_replays(&group, group_data) && s_read_bytes == 2u * GROUP_FRAME);
    s_mem[head_payload] ^= 1u;
    CHECK(!group_replays(&group, NULL) && s_read_bytes == 3u * GROUP_FRAME);
    s_mem[head_payload] ^= 1u;

    for (uint8_t fault_pass = 0u; fault_pass < group.passes; ++fault_pass) {
        const uint32_t fault_at = group_slot_address(group.head + fault_pass) + HDR + GROUP_FRAME - 1u;
        uint32_t lease = 0u;
        CHECK(od_imgstore_group_replay_begin(&group, &lease));
        CHECK(group_scan(lease, group_data, GROUP_BYTES));
        CHECK(od_imgstore_group_replay_start(lease));
        s_mem[fault_at] ^= 1u;
        uint8_t scratch[129];
        unsigned finished_passes = 0u;
        uint32_t passed_bytes = 0u;
        for (;;) {
            od_imgstore_group_chunk_t chunk = {0};
            const od_imgstore_group_step_t step =
                od_imgstore_group_next(lease, od_mut_span_make(scratch, sizeof scratch), &chunk);
            if (step != OD_IMGSTORE_GROUP_CHUNK) {
                CHECK(step == OD_IMGSTORE_GROUP_ERROR && chunk.bytes.n == 0u);
                break;
            }
            CHECK(od_imgstore_group_accept(lease, true));
            finished_passes += chunk.pass_end;
            passed_bytes += (uint32_t)chunk.bytes.n;
        }
        CHECK(finished_passes == fault_pass && passed_bytes >= fault_pass * GROUP_FRAME &&
              passed_bytes < (fault_pass + 1u) * GROUP_FRAME);
        CHECK(raw_owned && !od_imgstore_erase_all());
        od_imgstore_group_abort(lease);
        CHECK(!raw_owned);
        s_mem[fault_at] ^= 1u;
    }

    CASE("a modified pass-final scratch chunk is rechecked before it can reach the panel");
    uint32_t lease = 0u;
    uint8_t frame[GROUP_FRAME];
    od_imgstore_group_chunk_t final = {0};
    CHECK(od_imgstore_group_replay_begin(&group, &lease));
    CHECK(group_scan(lease, group_data, GROUP_BYTES));
    CHECK(od_imgstore_group_replay_start(lease));
    check_group_exclusive(lease);
    while (od_imgstore_group_next(lease, od_mut_span_make(frame, sizeof frame), &final) ==
           OD_IMGSTORE_GROUP_CHUNK && !final.pass_end) {
        CHECK(final.bytes.n > 0u && final.bytes.n <= OD_NOR_PAGE_SIZE);
        if (!od_imgstore_group_accept(lease, true)) break;
    }
    CHECK(final.pass_end && final.offset + final.bytes.n == GROUP_FRAME);
    if (final.bytes.n > 0u) frame[final.bytes.n - 1u] ^= 1u;
    CHECK(!od_imgstore_group_accept(lease, true) && raw_owned);
    od_imgstore_group_abort(lease);
    CHECK(!raw_owned);

    CASE("an I/O fault during draw never consumes a partial payload as verified");
    s_read_error_addr = second_payload + 11u;
    CHECK(!group_replays(&group, NULL));
    CHECK(!raw_owned);
    od_imgstore_unmount();
}

#if OD_SLOT_HINT_PERSIST
#include "od_action_app.h"
#include "od_flash_app.h"
#include "od_hal_crypto.h"
#include "od_slideshow.h"
#include "od_xfer.h"

void od_test_slot_hint_reboot(void);

bool od_xfer_active(void) { return false; }
bool od_action_app_display_busy(void) { return false; }
bool od_store_storing(void) { return od_imgstore_storing(); }
const od_store_info_t *od_store_status(void) { return od_imgstore_status(); }
void od_flash_store_wake(void) { abort(); }
void od_flash_store_sleep(void) { abort(); }
bool od_slideshow_app_scan(od_mut_span_t mask, uint8_t *count)
{
    (void)mask;
    (void)count;
    abort();
}
od_slideshow_result_t od_slideshow_app_queue(uint8_t slot)
{
    (void)slot;
    abort();
}
enum od_hal_crypto_status od_hal_crypto_random(uint8_t *bytes, uint16_t len)
{
    (void)bytes;
    (void)len;
    abort();
}

static uint8_t hint_saved[OD_SLOT_HINT_RECORD_BYTES];
static bool hint_present, hint_write_fail;
static unsigned hint_clear_attempts;

od_slot_hint_read_t od_slot_hint_app_read(od_mut_span_t out)
{
    CHECK(out.n == sizeof hint_saved);
    if (!hint_present) {
        return OD_SLOT_HINT_EMPTY;
    }
    memcpy(out.p, hint_saved, sizeof hint_saved);
    return OD_SLOT_HINT_RECORD;
}

bool od_slot_hint_app_replace(od_span_t data, bool required)
{
    CHECK(required == (data.n == 0u));
    hint_clear_attempts += required;
    if (hint_write_fail) {
        return false;
    }
    hint_present = data.n != 0u;
    if (hint_present) {
        CHECK(data.n == sizeof hint_saved);
        memcpy(hint_saved, data.p, sizeof hint_saved);
    }
    return true;
}

bool od_slot_hint_app_config_fingerprint(uint32_t generation, uint32_t *out)
{
    (void)generation;
    *out = GEOM;
    return true;
}

bool od_slot_hint_app_owner_id(uint8_t owner[OD_SLOT_HINT_ID_SIZE])
{
    memset(owner, 0, OD_SLOT_HINT_ID_SIZE);
    owner[0] = 4u;
    return true;
}

static od_imgstore_group_step_t scan_failure(uint32_t lease, uint32_t invalid, uint8_t code)
{
    uint8_t buffer[129];

    for (uint32_t read = 0u; read <= GROUP_BYTES;) {
        od_imgstore_group_chunk_t chunk = {0};
        const od_imgstore_group_step_t step =
            od_imgstore_group_next(lease, od_mut_span_make(buffer, sizeof buffer), &chunk);
        if (step != OD_IMGSTORE_GROUP_CHUNK) {
            CHECK(chunk.bytes.n == 0u);
            if (step == OD_IMGSTORE_GROUP_CONFIRM) {
                CHECK(read == GROUP_BYTES);
            }
            return step;
        }
        CHECK(chunk.offset == read);
        if (chunk.bytes.n == 0u || chunk.bytes.n > GROUP_BYTES - read) {
            break;
        }
        const uint32_t pixel = invalid >= read && invalid - read < chunk.bytes.n ? invalid : UINT32_MAX;
        if (read == 0u) {
            CHECK(!od_imgstore_group_accept_checked(lease, (uint32_t)chunk.bytes.n, code));
        }
        if (!od_imgstore_group_accept_checked(lease, pixel, code)) {
            return OD_IMGSTORE_GROUP_ERROR;
        }
        read += (uint32_t)chunk.bytes.n;
    }
    CHECK(false);
    return OD_IMGSTORE_GROUP_ERROR;
}

static void test_group_failure_hints(void)
{
    enum { SAME_CRC, DIFFERENT_CRC, IO, MEDIA_CHANGED, HEADER_CHANGED, ABORT_CONFIRM,
           SAME_PIXEL, DIFFERENT_PIXEL, DIFFERENT_CODE };
    const char *cases[] = {
        "two complete scans with the same wrong D confirm BAD",
        "different readback digests cannot confirm BAD",
        "confirmation read I/O cannot confirm BAD",
        "changed medium continuity cannot confirm BAD",
        "a changed header during confirmation cannot confirm BAD",
        "abort after CONFIRM releases the store without creating a hint",
        "the same invalid pixel and digest confirm BAD",
        "different invalid pixel offsets cannot confirm BAD",
        "different invalid pixel codes cannot confirm BAD",
    };

    for (unsigned trial = SAME_CRC; trial <= DIFFERENT_CODE; ++trial) {
        CASE(cases[trial]);
        group_setup();
        const od_imgstore_group_t group = group_description(0x42u);
        CHECK(write_group(&group));
        const uint32_t payload = group_slot_address(group.head) + HDR;
        s_read_start = payload;
        s_read_end = payload + GROUP_FRAME;
        const bool pixels = trial >= SAME_PIXEL;
        if (!pixels) {
            s_mem[payload] ^= 1u;
        }
        uint32_t lease = 0u;
        CHECK(od_imgstore_group_replay_begin(&group, &lease));
        CHECK(scan_failure(lease, pixels ? 3u : UINT32_MAX, 7u) == OD_IMGSTORE_GROUP_CONFIRM);
        CHECK(s_read_bytes == GROUP_FRAME && raw_owned && !od_imgstore_group_replay_start(lease));
        if (trial == DIFFERENT_CRC) {
            s_mem[payload + 1u] ^= 1u;
        } else if (trial == IO) {
            s_read_error_addr = payload + 1u;
        } else if (trial == MEDIA_CHANGED) {
            ++raw_media.continuity;
        } else if (trial == HEADER_CHANGED) {
            s_mem[group_slot_address(group.head + 1u) + 20u] ^= 1u;
        }
        const unsigned mutations = s_ops;
        if (trial != ABORT_CONFIRM) {
            const uint32_t pixel = trial == DIFFERENT_PIXEL ? 4u : pixels ? 3u : UINT32_MAX;
            CHECK(scan_failure(lease, pixel, trial == DIFFERENT_CODE ? 8u : 7u) == OD_IMGSTORE_GROUP_ERROR);
        }
        CHECK(!od_imgstore_group_replay_start(lease));
        od_imgstore_group_abort(lease);
        CHECK(!raw_owned && s_ops == mutations);
        if (trial != IO && trial != MEDIA_CHANGED && trial != ABORT_CONFIRM) {
            CHECK(s_read_bytes == 2u * GROUP_FRAME);
        }
        if (trial == HEADER_CHANGED) {
            s_mem[group_slot_address(group.head + 1u) + 20u] ^= 1u;
        }
        s_read_error_addr = UINT32_MAX;
        const bool bad = trial == SAME_CRC || trial == SAME_PIXEL;
        CHECK(od_imgstore_group_inspect(group.head, NULL) == OD_IMGSTORE_GROUP_HEAD);
        CHECK(od_imgstore_group_inspect_playable(group.head, false, NULL) ==
              (bad ? OD_IMGSTORE_GROUP_BAD : OD_IMGSTORE_GROUP_HEAD));
        CHECK(od_imgstore_group_inspect_playable(group.head, true, NULL) == OD_IMGSTORE_GROUP_HEAD);

        if (trial == SAME_CRC) {
            CASE("a BAD hint requires a fresh structural read and a verified repair retires it");
            s_read_error_addr = group_slot_address(group.head);
            CHECK(od_imgstore_group_inspect_playable(group.head, false, NULL) == OD_IMGSTORE_GROUP_IO);
            s_read_error_addr = UINT32_MAX;
            s_mem[payload] ^= 1u;
            CHECK(od_slot_hint_flush() && hint_present);
            hint_write_fail = true;
            CHECK(!group_replays(&group, group_data));
            CHECK(od_imgstore_group_inspect_playable(group.head, false, NULL) == OD_IMGSTORE_GROUP_BAD);
            hint_write_fail = false;
            CHECK(group_replays(&group, group_data));
            CHECK(!hint_present && s_ops == mutations);
            CHECK(od_imgstore_group_inspect_playable(group.head, false, NULL) == OD_IMGSTORE_GROUP_HEAD);
        } else if (trial == SAME_PIXEL) {
            CASE("failed durable invalidation refuses erase before the first NOR mutation");
            CHECK(od_slot_hint_flush() && hint_present);
            hint_write_fail = true;
            CHECK(!od_imgstore_erase(group.head) && s_ops == mutations && hint_present);
            hint_write_fail = false;
            CHECK(od_imgstore_erase(group.head) && s_ops > mutations && !hint_present);
        }
        od_imgstore_unmount();
    }
}
static void persist_failed_group(const od_imgstore_group_t *group)
{
    uint32_t lease = 0u;
    const uint32_t payload = group_slot_address(group->head) + HDR;

    s_mem[payload] ^= 1u;
    CHECK(od_imgstore_group_replay_begin(group, &lease));
    CHECK(scan_failure(lease, UINT32_MAX, 0u) == OD_IMGSTORE_GROUP_CONFIRM);
    CHECK(scan_failure(lease, UINT32_MAX, 0u) == OD_IMGSTORE_GROUP_ERROR);
    CHECK(!raw_owned && od_slot_hint_contains(group->head, group->digest, group->key));
    CHECK(od_slot_hint_flush() && hint_present);
}

static void test_group_evicted_repair(void)
{
    CASE("replay retires a durable hint that the RAM FIFO has evicted");
    sim_power_on(128u * 1024u, 0x11u);
    CHECK(od_imgstore_mount(&PINS, GEOM, PAYLOAD_MAX));
    const od_imgstore_group_t group = group_description(0x62u);
    CHECK(write_group(&group));
    persist_failed_group(&group);
    od_test_slot_hint_reboot();
    CHECK(od_imgstore_group_inspect_playable(group.head, false, NULL) == OD_IMGSTORE_GROUP_BAD);
    for (uint8_t i = 0u; i < OD_SLOT_HINT_ENTRIES; ++i) {
        od_slot_hint_record((uint8_t)(4u + 2u * i), 9u, 1u);
    }
    CHECK(!od_slot_hint_contains(group.head, group.digest, group.key) && hint_present);
    s_mem[group_slot_address(group.head) + HDR] ^= 1u;
    const unsigned mutations = s_ops;
    hint_write_fail = true;
    CHECK(!group_replays(&group, group_data) && hint_present && s_ops == mutations);
    hint_write_fail = false;
    CHECK(group_replays(&group, group_data) && !hint_present && s_ops == mutations);

    CASE("on the next boot the repaired group is eligible for automatic playback");
    od_test_slot_hint_reboot();
    od_flash_nor_deinit();
    CHECK(od_imgstore_mount(&PINS, GEOM, PAYLOAD_MAX));
    CHECK(od_imgstore_group_inspect_playable(group.head, false, NULL) == OD_IMGSTORE_GROUP_HEAD);
    CHECK(s_ops == mutations && !raw_owned);
    od_imgstore_unmount();
}

static void test_group_invalidation_scope(void)
{
    CASE("when ordinary-only media cannot bind hints, a full clear fences ordinary mutation");
    group_setup();
    od_imgstore_group_t group = group_description(0x63u);
    CHECK(write_group(&group));
    persist_failed_group(&group);
    raw_media.proof = OD_RAW_MEDIA_ORDINARY_ONLY;
    raw_media.fixed = true;
    unsigned mutations = s_ops;
    hint_write_fail = true;
    CHECK(!od_imgstore_begin(0u, 1u, 1u, 0u, 1u, 1u) && s_ops == mutations && hint_present);
    CHECK(!od_imgstore_erase(0u) && s_ops == mutations && hint_present);
    hint_write_fail = false;
    CHECK(od_imgstore_begin(0u, 1u, 1u, 0u, 1u, 1u));
    CHECK(!hint_present && s_ops > mutations);
    od_imgstore_abort();
    od_imgstore_unmount();

    CASE("erasing a proven orphan retires a hint for its former head first");
    group_setup();
    group = group_description(0x64u);
    CHECK(write_group(&group));
    persist_failed_group(&group);
    const uint8_t member = group.head + 1u;
    mutations = s_ops;
    CHECK(!od_imgstore_erase(member) && hint_present && s_ops == mutations);
    memset(s_mem + group_slot_address(group.head), 0xff, HDR);
    CHECK(od_imgstore_group_inspect(member, NULL) == OD_IMGSTORE_GROUP_ORPHAN);
    hint_write_fail = true;
    CHECK(!od_imgstore_erase(member) && hint_present && s_ops == mutations);
    hint_write_fail = false;
    CHECK(od_imgstore_erase(member) && !hint_present && s_ops > mutations);
    CHECK(!od_slot_hint_contains(group.head, group.digest, group.key));
    od_imgstore_unmount();

    CASE("failed retirement on a medium change does not reimport the old record");
    group_setup();
    group = group_description(0x65u);
    CHECK(write_group(&group));
    persist_failed_group(&group);
    hint_write_fail = true;
    const unsigned clear_attempts = hint_clear_attempts;
    raw_media.serial[0] ^= 1u;
    CHECK(od_imgstore_group_inspect_playable(group.head, false, NULL) == OD_IMGSTORE_GROUP_HEAD);
    CHECK(hint_clear_attempts == clear_attempts + 1u);
    CHECK(hint_present && !od_slot_hint_contains(group.head, group.digest, group.key));
    raw_media.serial[0] ^= 1u;
    CHECK(od_imgstore_group_inspect_playable(group.head, false, NULL) == OD_IMGSTORE_GROUP_HEAD);
    CHECK(hint_present && !od_slot_hint_contains(group.head, group.digest, group.key));
    hint_write_fail = false;
    CHECK(od_slot_hint_clear() && !hint_present);
    od_imgstore_unmount();
}

static void test_group_selection_status(void)
{
    CASE("a structurally matching head survives the legacy slot read and native wake mount");
    group_setup();
    const od_imgstore_group_t group = group_description(0x61u);
    CHECK(write_group(&group));
    od_slideshow_restore(group.head);
    const od_slideshow_identity_t identity = {
        .digest = group.digest, .fingerprint = group.key, .role = OD_SLIDESHOW_ROLE_HEAD,
    };
    od_slideshow_note_identity(group.head, &identity);
    CHECK(od_slideshow_validate_retained() && od_slideshow_panel_slot() == group.head);
    od_imgstore_slot_t slot = {0};
    CHECK(od_imgstore_slot(group.head, &slot) && slot.state == OD_SLOT_BAD);
    CHECK(od_slideshow_panel_slot() == group.head);
    od_flash_nor_deinit();
    CHECK(od_imgstore_mount(&PINS, GEOM, PAYLOAD_MAX));
    CHECK(od_slideshow_panel_slot() == group.head && od_slideshow_cursor() == group.head);

    CASE("ordinary-only fixed media skip heads but still report ordinary slots");
    CHECK(put_image(0u, 3u, 713u, 41u, NULL));
    raw_media.proof = OD_RAW_MEDIA_ORDINARY_ONLY;
    raw_media.fixed = true;
    CHECK(od_imgstore_group_inspect(group.head, NULL) == OD_IMGSTORE_GROUP_HEAD);
    CHECK(od_imgstore_group_inspect_playable(group.head, false, NULL) == OD_IMGSTORE_GROUP_BAD);
    CHECK(od_imgstore_group_inspect_playable(group.head, true, NULL) == OD_IMGSTORE_GROUP_BAD);
    CHECK(od_imgstore_group_inspect_playable(0u, false, NULL) == OD_IMGSTORE_GROUP_ORDINARY);
    uint32_t lease = 0u;
    CHECK(!od_imgstore_group_replay_begin(&group, &lease) && !raw_owned);
    od_imgstore_unmount();
}
#endif

static void test_groups_erase(void)
{
    CASE("a recognizable partial ODM1 magic requires explicit erase");
    group_setup();
    memcpy(s_mem + group_slot_address(1u), "ODM", 3u);
    CHECK(od_imgstore_group_inspect(1u, NULL) == OD_IMGSTORE_GROUP_BAD);
    CHECK(!od_imgstore_begin(1u, 1u, 1u, 0u, 1u, 1u));
    CHECK(od_imgstore_erase(1u));
    od_imgstore_unmount();

    CASE("ordinary-only media require fixed backing to erase named reservations");
    for (unsigned all = 0; all < 2; ++all) {
        group_setup();
        const od_imgstore_group_t stored = group_description(0x92u);
        CHECK(write_group(&stored));
        raw_media.proof = OD_RAW_MEDIA_ORDINARY_ONLY;
        raw_media.fixed = false;
        const unsigned ops = s_ops;
        CHECK(!(all ? od_imgstore_erase_all() : od_imgstore_erase(stored.head)));
        raw_media.fixed = true;
        uint32_t lease = 0u;
        CHECK(!od_imgstore_group_begin(&stored, &lease));
        CHECK(!od_imgstore_group_replay_begin(&stored, &lease));
        CHECK(!raw_owned && s_ops == ops);
        CHECK(all ? od_imgstore_erase_all() : od_imgstore_erase(stored.head));
        CHECK(sim_erased(group_slot_address(stored.head), OD_NOR_SECTOR_SIZE));
        if (!all) {
            CHECK(od_imgstore_group_inspect(stored.head + 1u, NULL) == OD_IMGSTORE_GROUP_ORPHAN);
            CHECK(od_imgstore_erase(stored.head + 1u));
        }
        od_imgstore_unmount();
    }

    CASE("ERASE_ALL needs no named owner when every slot is ordinary");
    group_setup();
    CHECK(put_image(0u, 0x27u, 521u, 64u, NULL));
    raw_busy = true;
    CHECK(od_imgstore_erase_all());
    CHECK(sim_erased(group_slot_address(0u), OD_NOR_SECTOR_SIZE));
    od_imgstore_unmount();

    CASE("ERASE_ALL stops at a failed head and factory erase still scrubs every image sector");
    group_setup();
    const od_imgstore_group_t group = group_description(0xc3u);
    CHECK(put_image(0u, 0x27u, 521u, 64u, NULL));
    CHECK(write_group(&group));
    const uint32_t head = group_slot_address(group.head);
    const uint32_t tail = group_slot_address(group.head + 1u);
    const unsigned before = s_ops;
    s_erase_defect_addr = head;
    CHECK(!od_imgstore_erase_all() && !raw_owned);
    CHECK(s_ops == before + 2u && memcmp(s_mem + tail, "ODM1", 4u) == 0);
    s_erase_defect_addr = UINT32_MAX;
    CHECK(od_imgstore_erase_part(&PINS));
    CHECK(sim_erased(OD_NOR_SECTOR_SIZE, s_size - OD_NOR_SECTOR_SIZE));
    CHECK(memcmp(s_mem, "IDIS", 4u) == 0 && !od_imgstore_status()->mounted);
    od_imgstore_unmount();
}

static void test_groups_power_cut(void)
{
    static uint8_t base[64u * 1024u], base_programs[sizeof base];
    uint8_t old_data[GROUP_BYTES];
    uint32_t spans[sizeof s_mutations / sizeof s_mutations[0]];

    CASE("head-last replacement tolerates cuts at every header byte and each erase/program boundary");
    group_setup();
    const od_imgstore_group_t old = group_description(0x37u);
    memcpy(old_data, group_data, sizeof old_data);
    CHECK(put_image(0u, 7u, 413u, 19u, NULL) && write_group(&old));
    memcpy(base, s_mem, sizeof base);
    memcpy(base_programs, s_prog, sizeof base_programs);
    const od_imgstore_group_t replacement = group_description(0x68u);
    s_ops = 0u;
    CHECK(write_group(&replacement));
    const unsigned operations = s_ops;
    CHECK(operations > replacement.passes && operations <= sizeof spans / sizeof spans[0]);
    if (operations > sizeof spans / sizeof spans[0]) return;
    for (unsigned i = 0; i < operations; ++i) spans[i] = s_mutations[i].length;
    od_imgstore_unmount();

    unsigned old_heads = 0u, unavailable_heads = 0u, new_heads = 0u;
    for (unsigned op = 0; op < operations; ++op) {
        const uint32_t len = spans[op];
        const bool header = op >= operations - replacement.passes;
        for (uint32_t byte = 0u;; byte += header ? 1u : (byte < 1u ? 1u : len - byte)) {
            memcpy(s_mem, base, sizeof base);
            memcpy(s_prog, base_programs, sizeof base_programs);
            CHECK(od_imgstore_mount(&PINS, GEOM, PAYLOAD_MAX));
            s_ops = 0u;
            s_cut_op = (long)op;
            s_cut_byte = byte;
            CHECK(!write_group(&replacement) && s_dead && !raw_owned);
            od_imgstore_unmount();

            s_dead = false;
            s_cut_op = -1;
            const unsigned mutations = s_ops;
            CHECK(od_imgstore_mount(&PINS, GEOM, PAYLOAD_MAX));
            CHECK(s_ops == mutations && image_is(0u, 7u, 413u));
            od_imgstore_group_t recovered;
            if (od_imgstore_group_inspect(replacement.head, &recovered) == OD_IMGSTORE_GROUP_HEAD) {
                if (same_group(&recovered, &old)) {
                    ++old_heads;
                    CHECK(op == 0u && byte == 0u && group_replays(&old, old_data));
                } else {
                    ++new_heads;
                    CHECK(same_group(&recovered, &replacement) && op == operations - 1u &&
                          group_replays(&replacement, group_data));
                }
            } else {
                ++unavailable_heads;
            }
            CHECK(s_ops == mutations && !raw_owned);
            od_imgstore_unmount();
            if (byte == len) break;
        }
    }
    CHECK(old_heads == 1u && new_heads >= 1u && unavailable_heads > 0u);
}
