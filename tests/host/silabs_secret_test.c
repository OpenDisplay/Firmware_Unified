#include "od_hal_secret.h"
#include "nvm3_default.h"

#include <stdlib.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) abort(); } while (0)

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
    nvm3_fake_write_status = SL_STATUS_FAIL;
    data[0]++;
    CHECK(od_hal_secret_put(id, data, sizeof(data)) == OD_SECRET_UNCERTAIN);
    memcpy(nvm3_fake_key.bytes, nvm3_fake_last_write, nvm3_fake_last_write_len);
    nvm3_fake_key.len = nvm3_fake_last_write_len;
    CHECK(od_hal_secret_lookup(id, out, sizeof(out)) == OD_SECRET_OK);
    CHECK(memcmp(data, out, sizeof(out)) == 0);
    return 0;
}
