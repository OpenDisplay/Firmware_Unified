#include "od_store.h"

#include "od_imgstore.h"

const od_store_info_t *od_store_status(void)
{
    return od_imgstore_status();
}

bool od_store_storing(void)
{
    return od_imgstore_storing();
}

bool od_store_slot(uint8_t index, od_store_slot_t *out)
{
    return od_imgstore_slot(index, out);
}

#if OD_CAP_SLIDESHOW
uint8_t od_store_playable(od_mut_span_t mask)
{
    return od_imgstore_playable(mask);
}
#endif

bool od_store_erase(uint8_t index)
{
    return od_imgstore_erase(index);
}

bool od_store_erase_all(void)
{
    return od_imgstore_erase_all();
}

bool od_store_begin(uint8_t index, uint16_t w, uint16_t h, uint8_t scheme,
                    uint8_t passes, uint32_t payload_len)
{
    return od_imgstore_begin(index, w, h, scheme, passes, payload_len);
}

bool od_store_write(const uint8_t *data, uint32_t len)
{
    return od_imgstore_write(data, len);
}

bool od_store_finish(uint32_t *digest_out)
{
    return od_imgstore_finish(digest_out);
}

void od_store_abort(void)
{
    od_imgstore_abort();
}

bool od_store_read(uint8_t index, uint32_t offset, uint8_t *dst, uint32_t len)
{
    return od_imgstore_read(index, offset, dst, len);
}
