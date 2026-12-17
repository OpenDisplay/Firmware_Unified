/* The seven experimental image-store and action hooks, as link-time stubs.
 *
 * od_dispatch_ops.h expands these rows whenever OD_CAP_IMGSTORE is set, which the silabs profile
 * does, so every executable linking od_shared_silabs owes definitions even when the test has
 * nothing to do with flash. The real hooks live in targets/efr32bg22-slc/od_cmd_flash.c and reach
 * an SPI NOR through a bit-banged HAL built on em_gpio -- faking that to answer an opcode no
 * fixture here exercises would buy nothing.
 *
 * OD_CMD_UNKNOWN is the honest answer: it is exactly what a build without the subsystem returns,
 * so a corpus or fault test that unexpectedly routes one of these opcodes sees the unknown-opcode
 * NACK rather than a silently plausible reply.
 */
#include "od_caps.h"
#include "od_cmd_app.h"
#include "od_flash_app.h"
#include "od_slideshow.h"

#if OD_CAP_IMGSTORE

#define STUB(fn)                                                       \
    od_cmd_result_t fn(const od_cmd_ctx_t *ctx, od_span_t body)        \
    { (void)ctx; (void)body; return OD_CMD_UNKNOWN; }

STUB(od_cmd_app_flash_info)
STUB(od_cmd_app_flash_list)
STUB(od_cmd_app_flash_erase)
STUB(od_cmd_app_flash_preload)
STUB(od_cmd_app_flash_display)
STUB(od_cmd_app_action_info)
STUB(od_cmd_app_action_fire)

int od_cmd_flash_take_arm(const od_reply_t *owner)
{
    (void)owner;
    return OD_FLASH_ARM_NONE;
}

#if OD_TEST_REAL_SILABS_PIPE && OD_CAP_BLE_CLAIM
od_reply_t od_test_flash_cleared;
void od_cmd_flash_clear_arm(const od_reply_t *owner) { od_test_flash_cleared = *owner; }
#else
void od_cmd_flash_clear_arm(const od_reply_t *owner) { (void)owner; }
#endif
void od_cmd_flash_invalidate_arms(void) { }

bool od_xfer_app_begin_store(uint8_t slot, const od_color_geometry_t *geometry,
                             bool was_protected)
{
    (void)was_protected;
    (void)slot;
    (void)geometry;
    return false;
}

#endif

#if OD_CAP_SLIDESHOW
void od_slideshow_note_refresh(bool from_slot, uint8_t slot, uint32_t digest)
{
    (void)from_slot;
    (void)slot;
    (void)digest;
}
#endif
