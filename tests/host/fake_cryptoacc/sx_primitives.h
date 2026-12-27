#ifndef FAKE_SX_PRIMITIVES_H
#define FAKE_SX_PRIMITIVES_H
#include <stdint.h>

typedef struct {
    uint8_t *addr;
    uint32_t len;
} block_t;

static inline block_t block_t_convert(const void *p, uint32_t n)
{
    return (block_t){ (uint8_t *)p, n };
}

uint32_t ecc_point_mul(block_t, block_t, block_t, block_t, uint32_t, uint32_t);
uint32_t ecc_point_add(block_t, block_t, block_t, block_t, uint32_t, uint32_t);
#endif
