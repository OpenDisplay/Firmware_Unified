/* Simulate engines which write part of the output before reporting failure. */
static bool fail_share, fail_secret;
static unsigned share_calls, secret_calls;

enum od_hal_crypto_status __real_od_hal_crypto_spake2_share(uint8_t *, const uint8_t *,
                                                            const uint8_t *);
enum od_hal_crypto_status __wrap_od_hal_crypto_spake2_share(uint8_t *out, const uint8_t *y,
                                                            const uint8_t *w)
{
    ++share_calls;
    if (!fail_share)
        return __real_od_hal_crypto_spake2_share(out, y, w);
    memset(out, 0xa5, 33);
    return OD_HAL_CRYPTO_ERROR;
}

enum od_hal_crypto_status __real_od_hal_crypto_spake2_secret(uint8_t *, const uint8_t *,
                                                             const uint8_t *, const uint8_t *);
enum od_hal_crypto_status __wrap_od_hal_crypto_spake2_secret(uint8_t *out, const uint8_t *y,
                                                             const uint8_t *w, const uint8_t *peer)
{
    ++secret_calls;
    if (!fail_secret)
        return __real_od_hal_crypto_spake2_secret(out, y, w, peer);
    memset(out, 0xa5, 33);
    return OD_HAL_CRYPTO_ERROR;
}
