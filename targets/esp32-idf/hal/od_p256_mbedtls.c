#include "od_hal_crypto.h"
#include "od_spake2.h"
#include "mbedtls/ecp.h"

static int claim_rng(void *ctx, unsigned char *out, size_t len)
{
    (void)ctx;
    if (len > UINT16_MAX || od_hal_crypto_random(out, (uint16_t)len) != OD_HAL_CRYPTO_OK)
        return MBEDTLS_ERR_ECP_RANDOM_FAILED;
    return 0;
}

/* With no peer, form B = y*G + w*N. With a peer, form T = A + w*(-M)
 * and return K = y*T. The group owns mutable precomputation tables. */
static enum od_hal_crypto_status claim_point(uint8_t out[65], const uint8_t y[32],
        const uint8_t w[32], const uint8_t *peer)
{
    enum od_hal_crypto_status status = OD_HAL_CRYPTO_ERROR;
    mbedtls_ecp_group group;
    mbedtls_ecp_point a, mask, sum;
    mbedtls_mpi scalar, password;
    size_t len = 0;

    mbedtls_ecp_group_init(&group);
    mbedtls_ecp_point_init(&a);
    mbedtls_ecp_point_init(&mask);
    mbedtls_ecp_point_init(&sum);
    mbedtls_mpi_init(&scalar);
    mbedtls_mpi_init(&password);

    if (mbedtls_ecp_group_load(&group, MBEDTLS_ECP_DP_SECP256R1) ||
        mbedtls_mpi_read_binary(&password, w, 32) ||
        mbedtls_ecp_point_read_binary(&group, &mask, peer ? od_spake2_minus_m : od_spake2_n, 65))
        goto cleanup;

    if (peer) {
        if (mbedtls_ecp_point_read_binary(&group, &a, peer, 65) ||
            mbedtls_mpi_lset(&scalar, 1))
            goto cleanup;
    } else if (mbedtls_mpi_read_binary(&scalar, y, 32)) {
        goto cleanup;
    }
    if (mbedtls_ecp_muladd(&group, &sum, &scalar, peer ? &a : &group.G, &password, &mask))
        goto cleanup;
    if (mbedtls_ecp_is_zero(&sum)) {
        if (peer)
            status = OD_HAL_CRYPTO_BAD_POINT;
        goto cleanup;
    }

    /* A is no longer needed, so its storage can hold K. */
    if (peer && (mbedtls_mpi_read_binary(&scalar, y, 32) ||
                 mbedtls_ecp_mul(&group, &a, &scalar, &sum, claim_rng, NULL) ||
                 mbedtls_ecp_is_zero(&a)))
        goto cleanup;
    if (mbedtls_ecp_point_write_binary(&group, peer ? &a : &sum,
            MBEDTLS_ECP_PF_UNCOMPRESSED, &len, out, 65) == 0 && len == 65)
        status = OD_HAL_CRYPTO_OK;

cleanup:
    mbedtls_mpi_free(&password);
    mbedtls_mpi_free(&scalar);
    mbedtls_ecp_point_free(&sum);
    mbedtls_ecp_point_free(&mask);
    mbedtls_ecp_point_free(&a);
    mbedtls_ecp_group_free(&group);
    return status;
}

enum od_hal_crypto_status od_hal_crypto_spake2_share(uint8_t share[65],
        const uint8_t y[32], const uint8_t w[32])
{
    return claim_point(share, y, w, NULL);
}

enum od_hal_crypto_status od_hal_crypto_spake2_secret(uint8_t k[65],
        const uint8_t y[32], const uint8_t w[32], const uint8_t peer[65])
{
    return claim_point(k, y, w, peer);
}
