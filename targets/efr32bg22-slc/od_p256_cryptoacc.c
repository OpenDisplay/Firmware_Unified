#include "od_hal_crypto.h"
#include "od_spake2.h"
#include "inner.h"
#include "cryptoacc_management.h"
#include "ba414ep_config.h"
#include "sx_ecc_curves.h"
#include "sx_primitives.h"
#include <stdbool.h>
#include <string.h>

/* Dispatch pump only. Bare-metal PSA and the Bluetooth host run serially
 * in the superloop. Link-layer AES uses RADIOAES. CRYPTOACC management
 * controls clocks here and takes a lock only in threaded SDK builds. */
static bool acquire(void)
{
    return psa_crypto_init() == PSA_SUCCESS && cryptoacc_management_acquire() == PSA_SUCCESS;
}

static enum od_hal_crypto_status finish(uint8_t tmp[128], enum od_hal_crypto_status status)
{
    /* sx_primitives stores points in 6..13, scalar in 14 and masking
     * randomness in 15. Big-endian operands occupy the end of each slot. */
    br_wipe(tmp, 128);
    for (uint32_t slot = BA414EP_MEMLOC_6; slot <= BA414EP_MEMLOC_15; ++slot)
        mem2CryptoRAM_rev(block_t_convert(tmp, 32), 32, slot);
    return cryptoacc_management_release() == PSA_SUCCESS ? status : OD_HAL_CRYPTO_ERROR;
}

static uint32_t mul(const uint8_t *scalar, const uint8_t *point, uint8_t *out)
{
    return ecc_point_mul(sx_ecc_curve_p256.params, block_t_convert(scalar, 32),
                         block_t_convert(point, 64), block_t_convert(out, 64),
                         32, sx_ecc_curve_p256.pk_flags);
}

static uint32_t add(const uint8_t *a, const uint8_t *b, uint8_t *out)
{
    return ecc_point_add(sx_ecc_curve_p256.params, block_t_convert(a, 64),
                         block_t_convert(b, 64), block_t_convert(out, 64),
                         32, sx_ecc_curve_p256.pk_flags);
}

enum od_hal_crypto_status od_hal_crypto_spake2_share(uint8_t share[65],
        const uint8_t y[32], const uint8_t w[32])
{
    uint8_t tmp[128];
    enum od_hal_crypto_status status = OD_HAL_CRYPTO_ERROR;
    if (!acquire())
        return status;

    /* G follows p and q in the SDK parameter block. For finite points
     * equal x means doubling or cancellation, both unsafe on this adder. */
    if (mul(y, sx_ecc_curve_p256.params.addr + 64, tmp) != CRYPTOLIB_SUCCESS ||
        mul(w, od_spake2_n + 1, tmp + 64) != CRYPTOLIB_SUCCESS ||
        memcmp(tmp, tmp + 64, 32) == 0 ||
        add(tmp, tmp + 64, share + 1) != CRYPTOLIB_SUCCESS)
        goto cleanup;
    share[0] = 4;
    status = OD_HAL_CRYPTO_OK;
cleanup:
    return finish(tmp, status);
}

enum od_hal_crypto_status od_hal_crypto_spake2_secret(uint8_t k[65],
        const uint8_t y[32], const uint8_t w[32], const uint8_t peer[65])
{
    uint8_t tmp[128];
    enum od_hal_crypto_status status = OD_HAL_CRYPTO_ERROR;
    if (!acquire())
        return status;

    if (mul(w, od_spake2_minus_m + 1, tmp) != CRYPTOLIB_SUCCESS)
        goto cleanup;
    if (memcmp(tmp, peer + 1, 32) == 0) {
        status = OD_HAL_CRYPTO_BAD_POINT;
        goto cleanup;
    }
    if (add(peer + 1, tmp, tmp + 64) != CRYPTOLIB_SUCCESS ||
        mul(y, tmp + 64, k + 1) != CRYPTOLIB_SUCCESS)
        goto cleanup;
    k[0] = 4;
    status = OD_HAL_CRYPTO_OK;
cleanup:
    return finish(tmp, status);
}
