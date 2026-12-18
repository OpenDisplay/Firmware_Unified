#ifndef OD_TEST_FAKE_SILABS_NVM3_PAGE_H
#define OD_TEST_FAKE_SILABS_NVM3_PAGE_H

#include <stdint.h>
#include <stdbool.h>

typedef struct { uint32_t data[5]; } nvm3_PageHdr_t;
#define NVM3_PAGE_HEADER_WSIZE 5u
enum { nvm3_PageStateGood, nvm3_PageStateGoodEip, nvm3_PageStateBad };
static inline uint32_t nvm3_pageGetState(nvm3_PageHdr_t *page) { return page->data[0]; }

static inline bool nvm3_pageStateIsGood(uint32_t state)
{
    return state == nvm3_PageStateGood || state == nvm3_PageStateGoodEip;
}

#endif
