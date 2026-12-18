#include "od_hal_secret.h"
#include "nvm3_default.h"

#include "em_device.h"
#include "nvm3_page.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s\n", #x); abort(); } } while (0)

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

    /* Keep independent siblings live through both outcomes. */
    CHECK(od_hal_secret_write(OD_HAL_SECRET_MARKER, data, 12));
    CHECK(od_hal_secret_write(OD_HAL_SECRET_STATE, data, 16));
    CHECK(od_hal_secret_write(OD_HAL_SECRET_BUTTONS, data, 26));
    CHECK(nvm3_writeData(nvm3_defaultHandle, 0x0F4401u, data, 5) == SL_STATUS_OK);
    CHECK(nvm3_writeData(nvm3_defaultHandle, 0x40000u, data, 8) == SL_STATUS_OK);

    /* Failed write, old cache, new flash. */
    nvm3_fake_object_t cached = nvm3_fake_key;
#endif
    nvm3_fake_write_status = SL_STATUS_FAIL;
    data[0]++;
    CHECK(od_hal_secret_put(id, data, sizeof(data)) == OD_SECRET_UNCERTAIN);
    memcpy(nvm3_fake_key.bytes, nvm3_fake_last_write, nvm3_fake_last_write_len);
#if OD_CAP_BLE_CLAIM
    nvm3_fake_cached_key = &cached;
    nvm3_fake_msc = MSC_STATUS_PENDING;
    CHECK(!od_hal_secret_read(id, out, sizeof(out)));
    CHECK(nvm3_fake_closes == 0);
    nvm3_fake_msc = 0;
    nvm3_fake_close_status = SL_STATUS_FAIL;
    CHECK(od_hal_secret_idle());
    CHECK(od_hal_secret_lookup(id, out, sizeof(out)) == OD_SECRET_IO);
    CHECK(nvm3_fake_closes == 1 && nvm3_defaultHandle->hasBeenOpened);
    nvm3_fake_close_status = SL_STATUS_OK;
    nvm3_fake_open_status = SL_STATUS_FAIL;
    CHECK(od_hal_secret_lookup(id, out, sizeof(out)) == OD_SECRET_IO);
    CHECK(!nvm3_defaultHandle->hasBeenOpened);
    CHECK(!od_hal_secret_write(OD_HAL_SECRET_STATE, data, 16));
    nvm3_fake_open_status = SL_STATUS_OK;
    CHECK(nvm3_initDefault() == SL_STATUS_OK);
    nvm3_fake_cached_key = &cached;
    nvm3_fake_read_status = SL_STATUS_NOT_FOUND;
    CHECK(od_hal_secret_lookup(id, out, sizeof(out)) == OD_SECRET_IO);
    nvm3_fake_read_status = SL_STATUS_OK;
#endif
    CHECK(od_hal_secret_lookup(id, out, sizeof(out)) == OD_SECRET_OK);
    CHECK(memcmp(data, out, sizeof(out)) == 0);
#if OD_CAP_BLE_CLAIM
    CHECK(nvm3_fake_closes == 3);

    /* Failed write, attempted value visible only through the cache. */
    data[0]++;
    CHECK(!od_hal_secret_write(id, data, sizeof(data)));
    memcpy(cached.bytes, data, sizeof(data));
    nvm3_fake_cached_key = &cached;
    uint32_t *pages = nvm3_defaultInit->nvmAdr;
    const size_t words = FLASH_PAGE_SIZE / sizeof(uint32_t);
    pages[words] = nvm3_PageStateGoodEip;
    CHECK(od_hal_secret_lookup(id, out, sizeof(out)) == OD_SECRET_IO);
    pages[words] = nvm3_PageStateBad;
    CHECK(!od_hal_secret_erase(id));
    pages[words] = nvm3_PageStateGood;
    pages[words - 1] = pages[3 * words - 1] = 0;
    CHECK(od_hal_secret_lookup(id, out, sizeof(out)) == OD_SECRET_IO);
    CHECK(nvm3_fake_closes == 3 && nvm3_defaultHandle->hasBeenOpened);
    pages[words - 1] = UINT32_MAX;
    CHECK(od_hal_secret_read(OD_HAL_SECRET_MARKER, out, 12) && out[0] == 1);
    CHECK(od_hal_secret_read(id, out, sizeof(out)) && out[0] == 2);
    CHECK(od_hal_secret_read(OD_HAL_SECRET_STATE, out, 16) && out[0] == 1);
    CHECK(od_hal_secret_read(OD_HAL_SECRET_BUTTONS, out, 26) && out[0] == 1);
    CHECK(nvm3_readData(nvm3_defaultHandle, 0x0F4401u, out, 5) == SL_STATUS_OK && out[0] == 1);
    CHECK(nvm3_readData(nvm3_defaultHandle, 0x40000u, out, 8) == SL_STATUS_OK && out[0] == 1);

    nvm3_fake_write_status = SL_STATUS_OK;
    nvm3_fake_after_write = MSC_STATUS_BUSY;
    CHECK(od_hal_secret_put(id, data, sizeof(data)) == OD_SECRET_UNCERTAIN);
    nvm3_fake_msc = nvm3_fake_after_write = 0;
    nvm3_fake_set_opened(false);
    CHECK(od_hal_secret_read(id, out, sizeof(out)) && out[0] == 3);
    nvm3_fake_delete_status = SL_STATUS_FAIL;
    CHECK(!od_hal_secret_erase(id));
    nvm3_fake_cached_key = &cached;
    nvm3_fake_key.present = false;
    CHECK(od_hal_secret_lookup(id, out, sizeof(out)) == OD_SECRET_MISSING);
    nvm3_fake_delete_status = SL_STATUS_OK;
    CHECK(od_hal_secret_erase(id));
#else
    nvm3_fake_msc = MSC_STATUS_PENDING;
    CHECK(od_hal_secret_read(id, out, sizeof(out)) && out[0] == 2);
    CHECK(nvm3_fake_closes == 0);
#endif
    return 0;
}
