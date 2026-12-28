#include "od_hal_secret.h"
#include "od_factory_reset.h"
#include "od_sec2.h"
#include "nvm3_default.h"

#include "em_device.h"
#include "nvm3_page.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s\n", #x); abort(); } } while (0)

#if OD_CAP_BLE_CLAIM
static unsigned reboots;
void od_hal_reset_reboot(void) { ++reboots; }

static void sibling_retry(nvm3_ObjectKey_t key)
{
    uint8_t data[8] = { 1 };
    CHECK(nvm3_defaultHandle->halHandle == &nvm3_halFlashHandle);
    CHECK(nvm3_defaultInit->halHandle == &nvm3_halFlashHandle);
    nvm3_fake_fault = HEADER_TIMEOUT;
    CHECK(nvm3_writeData(nvm3_defaultHandle, key, data, sizeof data) != SL_STATUS_OK);
    CHECK(nvm3_fake_msc == MSC_STATUS_PENDING);
    nvm3_fake_msc = 0;
    CHECK(nvm3_writeData(nvm3_defaultHandle, key, data, sizeof data) == SL_STATUS_OK);
}
#endif

int main(void)
{
    uint8_t out[28], data[28] = {1};
    const enum od_hal_secret_id id = OD_HAL_SECRET_KEY;

    nvm3_fake_reset();
    nvm3_fake_set_mounted(false);
    CHECK(od_hal_secret_lookup(id, out, sizeof(out)) == OD_SECRET_IO);
    CHECK(od_hal_secret_put(id, data, sizeof(data)) == OD_SECRET_IO);
    nvm3_fake_set_mounted(true);
    nvm3_fake_set_opened(false);
    CHECK(od_hal_secret_lookup(id, out, sizeof(out)) == OD_SECRET_MISSING);
    nvm3_fake_info_status = SL_STATUS_FAIL;
    CHECK(od_hal_secret_lookup(id, out, sizeof(out)) == OD_SECRET_IO);
    nvm3_fake_info_status = SL_STATUS_OK;
    CHECK(od_hal_secret_put(id, data, sizeof(data)) == OD_SECRET_OK);
    CHECK(od_hal_secret_lookup(id, out, sizeof(out)) == OD_SECRET_OK);
    CHECK(memcmp(data, out, sizeof(out)) == 0);
    nvm3_fake_read_status = SL_STATUS_NOT_FOUND;
    CHECK(od_hal_secret_lookup(id, out, sizeof(out)) == OD_SECRET_IO);
    nvm3_fake_read_status = SL_STATUS_OK;
    nvm3_fake_key.type++;
    CHECK(od_hal_secret_lookup(id, out, sizeof(out)) == OD_SECRET_MALFORMED);
    nvm3_fake_key.type--;
    nvm3_fake_key.len--;
    CHECK(od_hal_secret_lookup(id, out, sizeof(out)) == OD_SECRET_MALFORMED);
    nvm3_fake_key.len += 2;
    CHECK(od_hal_secret_lookup(id, out, sizeof(out)) == OD_SECRET_MALFORMED);
    nvm3_fake_key.len--;
#if OD_CAP_BLE_CLAIM
    CHECK(nvm3_fake_closes == 0);

    fake_cmu.CLKEN1 = 0;
    CHECK(od_hal_secret_idle());
    CHECK(fake_cmu.CLKEN1_SET == CMU_CLKEN1_MSC && fake_cmu.CLKEN1_CLR == CMU_CLKEN1_MSC);
    fake_cmu = (fake_cmu_t){ .CLKEN1 = CMU_CLKEN1_MSC };
    nvm3_fake_second_sample = MSC_STATUS_BUSY;
    CHECK(!od_hal_secret_idle());
    CHECK(nvm3_fake_msc == MSC_STATUS_BUSY);
    CHECK(od_hal_secret_lookup(id, out, sizeof(out)) == OD_SECRET_IO);
    nvm3_fake_msc = MSC_STATUS_PENDING;
    CHECK(!od_hal_secret_idle());
    CHECK(!od_hal_secret_erase(id));
    CHECK(od_hal_secret_put(id, data, sizeof(data)) == OD_SECRET_IO);
    CHECK(nvm3_fake_writes == 1 && !nvm3_fake_deletes && !fake_cmu.CLKEN1_CLR);
    nvm3_fake_msc = 0;

    sibling_retry(0x0F4401u);
    /* Keep independent siblings live through both outcomes. */
    CHECK(od_hal_secret_write(OD_HAL_SECRET_MARKER, data, 12));
    CHECK(od_hal_secret_write(OD_HAL_SECRET_STATE, data, 16));
    CHECK(od_hal_secret_write(OD_HAL_SECRET_BUTTONS, data, 26));
    CHECK(nvm3_writeData(nvm3_defaultHandle, 0x0F4401u, data, 5) == SL_STATUS_OK);
    CHECK(nvm3_writeData(nvm3_defaultHandle, 0x40000u, data, 8) == SL_STATUS_OK);

    /* Failed write, old cache, new flash. Until the controller drains,
     * neither direct bond writes nor clients that reopen may append. */
    nvm3_fake_object_t cached = nvm3_fake_key;
    nvm3_fake_after_write = MSC_STATUS_PENDING;
#endif
    nvm3_fake_write_status = SL_STATUS_FAIL;
    data[0]++;
    CHECK(od_hal_secret_put(id, data, sizeof(data)) == OD_SECRET_UNCERTAIN);
    memcpy(nvm3_fake_key.bytes, nvm3_fake_last_write, nvm3_fake_last_write_len);
#if OD_CAP_BLE_CLAIM
    nvm3_fake_cached_key = &cached;
    nvm3_fake_write_status = SL_STATUS_OK;
    CHECK(!nvm3_defaultHandle->hasBeenOpened && !fake_cmu.CLKEN1_CLR);
    CHECK(!od_hal_secret_read(id, out, sizeof(out)));
    CHECK(nvm3_writeData(nvm3_defaultHandle, 0x40000u, data, 8) == SL_STATUS_NOT_INITIALIZED);
    CHECK(nvm3_deleteObject(nvm3_defaultHandle, 0x0F4401u) == SL_STATUS_NOT_INITIALIZED);
    CHECK(nvm3_initDefault() != SL_STATUS_OK);
    CHECK(nvm3_fake_cursor_stale && !nvm3_fake_cursor_reused);
    nvm3_fake_msc = nvm3_fake_after_write = 0;
    nvm3_fake_open_status = SL_STATUS_FAIL;
    CHECK(od_hal_secret_idle());
    CHECK(od_hal_secret_lookup(id, out, sizeof(out)) == OD_SECRET_IO);
    CHECK(!od_hal_secret_write(OD_HAL_SECRET_STATE, data, 16));
    nvm3_fake_open_status = SL_STATUS_OK;
    CHECK(nvm3_initDefault() != SL_STATUS_OK);
    CHECK(od_hal_secret_read(id, out, sizeof(out)));
    CHECK(!nvm3_fake_cursor_stale);
    sibling_retry(0x40000u);
    CHECK(nvm3_writeData(nvm3_defaultHandle, 0x0F4421u, data, 8) == SL_STATUS_OK);
    CHECK(!nvm3_fake_cursor_reused);
    nvm3_fake_read_status = SL_STATUS_NOT_FOUND;
    CHECK(od_hal_secret_lookup(id, out, sizeof(out)) == OD_SECRET_IO);
    nvm3_fake_read_status = SL_STATUS_OK;
#endif
    CHECK(od_hal_secret_lookup(id, out, sizeof(out)) == OD_SECRET_OK);
    CHECK(memcmp(data, out, sizeof(out)) == 0);
#if OD_CAP_BLE_CLAIM
    CHECK(nvm3_fake_closes == 1);

    /* Failed write with no publication on an interrupted repack. The
     * SDK recovers both erase-in-progress and interrupted copy states. */
    uint32_t *pages = nvm3_defaultInit->nvmAdr;
    const size_t words = FLASH_PAGE_SIZE / sizeof(uint32_t);
    data[0]++;
    nvm3_fake_write_status = SL_STATUS_FAIL;
    memcpy(cached.bytes, data, sizeof(data));
    nvm3_fake_cached_key = &cached;
    pages[words] = nvm3_PageStateGoodEip;
    CHECK(!od_hal_secret_write(id, data, sizeof(data)));
    CHECK(pages[words] == nvm3_PageStateGood);
    CHECK(od_hal_secret_read(id, out, sizeof(out)) && out[0] == 2);
    pages[words - 1] = pages[3 * words - 1] = 0;
    nvm3_fake_cached_key = &cached;
    CHECK(!od_hal_secret_write(id, data, sizeof(data)));
    CHECK(od_hal_secret_read(id, out, sizeof(out)) && out[0] == 2);
    CHECK(nvm3_fake_closes == 3 && nvm3_defaultHandle->hasBeenOpened);
    pages[words] = nvm3_PageStateBad;
    CHECK(!od_hal_secret_write(id, data, sizeof(data)));
    CHECK(nvm3_initDefault() != SL_STATUS_OK);
    CHECK(od_hal_secret_lookup(id, out, sizeof(out)) == OD_SECRET_IO);
    pages[words] = nvm3_PageStateInvalidErased;
    CHECK(od_hal_secret_lookup(id, out, sizeof(out)) == OD_SECRET_IO);
    pages[words] = nvm3_PageStateGood;
    CHECK(od_hal_secret_read(OD_HAL_SECRET_MARKER, out, 12) && out[0] == 1);
    CHECK(od_hal_secret_read(id, out, sizeof(out)) && out[0] == 2);
    CHECK(od_hal_secret_read(OD_HAL_SECRET_STATE, out, 16) && out[0] == 1);
    CHECK(od_hal_secret_read(OD_HAL_SECRET_BUTTONS, out, 26) && out[0] == 1);
    CHECK(nvm3_readData(nvm3_defaultHandle, 0x0F4401u, out, 5) == SL_STATUS_OK && out[0] == 1);
    CHECK(nvm3_readData(nvm3_defaultHandle, 0x40000u, out, 8) == SL_STATUS_OK && out[0] == 1);

    /* A clean close also needs a usable reopen path. A completed
     * sibling erase cannot authorize later repairs of unknown media. */
    CHECK(nvm3_deinitDefault() == SL_STATUS_OK);
    CHECK(od_hal_secret_read(id, out, sizeof(out)) && out[0] == 2);
    const nvm3_HalHandle_t *hal = nvm3_defaultHandle->halHandle;
    const uint32_t good = nvm3_PageStateGood;
    CHECK(hal->pageErase(&pages[words]) == SL_STATUS_OK);
    CHECK(hal->writeWords(&pages[words], &good, 1) == SL_STATUS_OK);
    pages[words] = nvm3_PageStateInvalidErased;
    CHECK(!od_hal_secret_write(id, data, sizeof(data)));
    CHECK(!nvm3_defaultHandle->hasBeenOpened);
    pages[words] = nvm3_PageStateGood;
    CHECK(od_hal_secret_read(id, out, sizeof(out)) && out[0] == 2);

    /* A unique tombstone must never reach an interrupted copy page. */
    nvm3_fake_write_status = SL_STATUS_OK;
    nvm3_fake_fault = COPY_ERROR;
    CHECK(!od_hal_secret_erase(id));
    CHECK(od_hal_secret_read(id, out, sizeof(out)) && out[0] == 2);
    CHECK(!nvm3_fake_lost_deletes && !nvm3_fake_after_fault);
    sibling_retry(0x40000u);
    CHECK(nvm3_readData(nvm3_defaultHandle, 0x40000u, out, 8) == SL_STATUS_OK);

    /* Recovering an interrupted erase can itself fail. No bad-page
     * write or successful open is safe before the next clean scan. */
    for (unsigned failure = ERASE_TIMEOUT; failure <= HEADER_PENDING; ++failure) {
        pages[words] = nvm3_PageStateGoodEip;
        nvm3_fake_fault = (enum nvm3_fake_fault)failure;
        nvm3_fake_delete_status = SL_STATUS_FAIL;
        CHECK(!od_hal_secret_erase(id));
        CHECK(!od_hal_secret_idle() && !nvm3_defaultHandle->hasBeenOpened);
        CHECK(!nvm3_fake_after_fault);
        CHECK(nvm3_initDefault() != SL_STATUS_OK);
        nvm3_fake_msc = 0;
        if (failure == ERASE_TIMEOUT) pages[words] = nvm3_PageStateInvalidErased;
        CHECK(nvm3_initDefault() != SL_STATUS_OK);
        CHECK(nvm3_writeData(nvm3_defaultHandle, 0x40000u, data, 8) == SL_STATUS_NOT_INITIALIZED);
        CHECK(od_hal_secret_read(id, out, sizeof(out)) && out[0] == 2);
        CHECK(pages[words] == nvm3_PageStateGood);
    }
    nvm3_fake_delete_status = SL_STATUS_OK;

    /* A closed handle needs the same repair checks even when no
     * ownership operation has failed since the last successful scan. */
    CHECK(nvm3_deinitDefault() == SL_STATUS_OK);
    pages[words] = nvm3_PageStateGoodEip;
    nvm3_fake_fault = ERASE_TIMEOUT;
    struct od_sec2_records reopened;
    CHECK(od_sec2_owner_read(&reopened) && reopened.key_status == OD_SECRET_IO);
    CHECK(reopened.state_status == OD_SECRET_IO && !nvm3_defaultHandle->hasBeenOpened);
    CHECK(!nvm3_fake_after_fault && !od_hal_secret_idle());
    CHECK(nvm3_initDefault() != SL_STATUS_OK);
    CHECK(od_hal_secret_put(id, data, sizeof(data)) == OD_SECRET_IO);
    nvm3_fake_msc = 0;
    CHECK(od_sec2_owner_read(&reopened) && reopened.key_status == OD_SECRET_OK);
    CHECK(reopened.key[0] == 2 && reopened.state_status == OD_SECRET_OK);
    CHECK(pages[words] == nvm3_PageStateGood);
    sibling_retry(0x40000u);

    nvm3_fake_after_write = MSC_STATUS_BUSY;
    CHECK(od_hal_secret_put(id, data, sizeof(data)) == OD_SECRET_UNCERTAIN);
    nvm3_fake_msc = nvm3_fake_after_write = 0;
    CHECK(!nvm3_defaultHandle->hasBeenOpened);
    CHECK(od_hal_secret_read(id, out, sizeof(out)) && out[0] == 3);
    nvm3_fake_delete_status = SL_STATUS_FAIL;
    nvm3_fake_open_status = SL_STATUS_FAIL;
    CHECK(!od_hal_secret_erase(id));
    CHECK(!nvm3_defaultHandle->hasBeenOpened);
    nvm3_fake_open_status = SL_STATUS_OK;
    nvm3_fake_cached_key = &cached;
    nvm3_fake_key.present = false;
    CHECK(od_hal_secret_lookup(id, out, sizeof(out)) == OD_SECRET_MISSING);
    nvm3_fake_delete_status = SL_STATUS_OK;
    CHECK(od_hal_secret_erase(id));

    /* Boot's marker probe and resume can each fail before a later owner
     * recheck. An intact key must remain inaccessible in either case. */
    struct od_fr_marker marker = { .stage = OD_FR_STAGE_SCRUB };
    struct od_sec2_records records;
    od_fr_marker_encode(&marker, out);
    CHECK(od_hal_secret_write(OD_HAL_SECRET_MARKER, out, OD_FR_OS2R_LEN));
    const struct od_sec2_key_rec owner = { .origin = OD_SEC2_ORIGIN_CLAIMED, .gen = 1, .key = {7} };
    od_sec2_os2k_encode(&owner, data);
    CHECK(od_hal_secret_write(id, data, sizeof(data)));
    nvm3_fake_msc = MSC_STATUS_PENDING;
    CHECK(!od_fr_pending(NULL));
    nvm3_fake_msc = 0;
    CHECK(od_hal_secret_lookup(OD_HAL_SECRET_STATE, records.state, sizeof records.state) == OD_SECRET_IO);
    CHECK(!reboots);
    CHECK(od_sec2_owner_read(&records) && records.key_status == OD_SECRET_IO);
    CHECK(reboots == 1 && records.state_status == OD_SECRET_IO);
    CHECK(!od_sec2_evaluate(&records, NULL, false, &owner).known);
    CHECK(!od_hal_secret_write(OD_HAL_SECRET_MARKER, data, OD_FR_OS2R_LEN));
    CHECK(!od_hal_secret_erase(id));
    CHECK(od_fr_pending(NULL));
    nvm3_fake_read_status = SL_STATUS_FAIL;
    CHECK(!od_fr_pending(&marker));
    nvm3_fake_read_status = SL_STATUS_OK;
    CHECK(od_sec2_owner_read(&records) && records.key_status == OD_SECRET_IO);
    CHECK(reboots == 2);
    CHECK(od_fr_pending(&marker) && marker.stage == OD_FR_STAGE_SCRUB);
    CHECK(od_hal_secret_erase(OD_HAL_SECRET_MARKER));
    CHECK(od_sec2_owner_read(&records) && records.key_status == OD_SECRET_OK);
    CHECK(od_sec2_evaluate(&records, NULL, false, &owner).durable);
    nvm3_fake_write_status = SL_STATUS_FAIL;
    CHECK(!od_hal_secret_write(OD_HAL_SECRET_MARKER, out, OD_FR_OS2R_LEN));
    CHECK(!od_hal_secret_erase(id));
    CHECK(od_sec2_owner_read(&records) && records.key_status == OD_SECRET_OK);
    CHECK(od_sec2_evaluate(&records, NULL, false, &owner).durable && reboots == 2);
    nvm3_fake_msc = MSC_STATUS_PENDING;
    CHECK(!od_fr_pending(NULL));
    nvm3_fake_msc = 0;
    CHECK(od_hal_secret_lookup(OD_HAL_SECRET_STATE, records.state, sizeof records.state) == OD_SECRET_OK);
    CHECK(od_sec2_owner_read(&records) && records.key_status == OD_SECRET_OK);
    CHECK(od_sec2_evaluate(&records, NULL, false, &owner).durable && reboots == 2);
#else
    nvm3_fake_msc = MSC_STATUS_PENDING;
    CHECK(od_hal_secret_read(id, out, sizeof(out)) && out[0] == 2);
    CHECK(nvm3_fake_closes == 0);
#endif
    return 0;
}
