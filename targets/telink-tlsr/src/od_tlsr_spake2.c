#include "od_hal_crypto.h"
#include "od_spake2.h"

/* SPAKE2 needs internal point arithmetic. This unit also supplies the public
 * p256-m functions used by the SEC2 binding. */
#include "p256-m.c"

struct point {
    uint32_t x[8], y[8];
};

/* Shared validates both scalars and any peer before entering the HAL.
 * A NULL peer selects the device share. */
static enum od_hal_crypto_status compute(uint8_t out[65], const uint8_t y[32],
        const uint8_t w[32], const uint8_t *peer)
{
    struct {
        struct point a, mask, sum;
        uint32_t scalar[8];
    } t = { .scalar = {0} };
    enum od_hal_crypto_status status = OD_HAL_CRYPTO_ERROR;
    const uint8_t *base = peer ? od_spake2_minus_m : od_spake2_n;

    if (point_from_bytes(t.a.x, t.a.y, base + 1))
        goto cleanup;
    u256_from_bytes(t.scalar, w);
    scalar_mult(t.mask.x, t.mask.y, t.a.x, t.a.y, t.scalar);

    u256_from_bytes(t.scalar, y);
    if (peer) {
        if (point_from_bytes(t.a.x, t.a.y, peer + 1))
            goto cleanup;
    } else {
        scalar_mult(t.a.x, t.a.y, p256_gx, p256_gy, t.scalar);
    }

    point_add_or_double_leaky(t.sum.x, t.sum.y, t.a.x, t.a.y, t.mask.x, t.mask.y);
    /* p256-m encodes infinity as (0,0), which scalar_mult cannot accept. */
    if (!u256_diff0(t.sum.x) && !u256_diff0(t.sum.y)) {
        status = peer ? OD_HAL_CRYPTO_BAD_POINT : OD_HAL_CRYPTO_ERROR;
        goto cleanup;
    }

    out[0] = 0x04;
    if (peer) {
        scalar_mult(t.a.x, t.a.y, t.sum.x, t.sum.y, t.scalar);
        point_to_bytes(out + 1, t.a.x, t.a.y);
    } else {
        point_to_bytes(out + 1, t.sum.x, t.sum.y);
    }
    status = OD_HAL_CRYPTO_OK;
cleanup:
    /* Each p256-m multiplication leaves its recoded scalar s_odd and point
     * temporaries uncleared on its own stack, beyond this wipe. */
    zeroize(&t, sizeof t);
    return status;
}

enum od_hal_crypto_status od_hal_crypto_spake2_share(uint8_t share[65],
        const uint8_t y[32], const uint8_t w[32])
{
    return compute(share, y, w, NULL);
}

enum od_hal_crypto_status od_hal_crypto_spake2_secret(uint8_t k[65],
        const uint8_t y[32], const uint8_t w[32], const uint8_t peer[65])
{
    return compute(k, y, w, peer);
}
