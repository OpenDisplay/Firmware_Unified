/* Check the ESP adapter's operands, errors and ownership without a host curve implementation. */
#include "mbedtls/ecp.h"
#include "od_hal_crypto.h"
#include "od_spake2.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "failed " #expr "\n"); exit(1); } } while (0)

static const uint8_t y[32] = {[31] = 7}, w[32] = {[31] = 9};
static bool secret, zero_sum, zero_product, rng_fail, short_output;
static size_t rng_len;
static int live, calls, fail_at, draws;
enum { G = 10, A, N, MINUS_M, SUM, PRODUCT };

static int result(void)
{
    return ++calls == fail_at ? -1 : 0;
}

void mbedtls_ecp_group_init(mbedtls_ecp_group *g) { g->G.value = 0; ++live; }
void mbedtls_ecp_point_init(mbedtls_ecp_point *p) { p->value = 0; ++live; }
void mbedtls_mpi_init(mbedtls_mpi *m) { m->value = 0; ++live; }
void mbedtls_ecp_group_free(mbedtls_ecp_group *g) { CHECK(g->G.value == G); --live; }
void mbedtls_ecp_point_free(mbedtls_ecp_point *p) { CHECK(p->value >= 0); p->value = -1; --live; }
void mbedtls_mpi_free(mbedtls_mpi *m) { CHECK(m->value >= 0); m->value = -1; --live; }

int mbedtls_ecp_group_load(mbedtls_ecp_group *g, int id)
{
    CHECK(id == MBEDTLS_ECP_DP_SECP256R1 && g->G.value == 0);
    g->G.value = G;
    return result();
}

int mbedtls_mpi_read_binary(mbedtls_mpi *m, const unsigned char *buf, size_t len)
{
    CHECK(len == 32 && (buf == y || buf == w));
    m->value = buf[31];
    return result();
}

int mbedtls_mpi_lset(mbedtls_mpi *m, int value)
{
    m->value = value;
    return result();
}

int mbedtls_ecp_point_read_binary(const mbedtls_ecp_group *g, mbedtls_ecp_point *p,
                                  const unsigned char *buf, size_t len)
{
    CHECK(g->G.value == G && len == 65);
    if (!memcmp(buf, od_spake2_n, len))
        p->value = N;
    else if (!memcmp(buf, od_spake2_minus_m, len))
        p->value = MINUS_M;
    else {
        CHECK(!memcmp(buf, od_spake2_m, len));
        p->value = A;
    }
    return result();
}

int mbedtls_ecp_muladd(mbedtls_ecp_group *g, mbedtls_ecp_point *r, const mbedtls_mpi *m,
                       const mbedtls_ecp_point *p, const mbedtls_mpi *n, const mbedtls_ecp_point *q)
{
    CHECK(g->G.value == G && n->value == 9);
    CHECK(m->value == (secret ? 1 : 7));
    CHECK(p->value == (secret ? A : G));
    CHECK(q->value == (secret ? MINUS_M : N));
    r->value = zero_sum ? 0 : SUM;
    return result();
}

int mbedtls_ecp_is_zero(mbedtls_ecp_point *p) { return p->value == 0; }

enum od_hal_crypto_status od_hal_crypto_random(uint8_t *buf, uint16_t len)
{
    ++draws;
    CHECK(len == rng_len && buf);
    return rng_fail ? OD_HAL_CRYPTO_ERROR : OD_HAL_CRYPTO_OK;
}

int mbedtls_ecp_mul(mbedtls_ecp_group *g, mbedtls_ecp_point *r, const mbedtls_mpi *m,
                    const mbedtls_ecp_point *p, int (*rng)(void *, unsigned char *, size_t), void *ctx)
{
    unsigned char buf[32];
    CHECK(g->G.value == G && m->value == 7 && p->value == SUM && rng);
    if (rng(ctx, buf, rng_len))
        return -1;
    r->value = zero_product ? 0 : PRODUCT;
    return result();
}

int mbedtls_ecp_point_write_binary(const mbedtls_ecp_group *g, const mbedtls_ecp_point *p,
                                   int fmt, size_t *len, unsigned char *buf, size_t cap)
{
    CHECK(g->G.value == G && fmt == MBEDTLS_ECP_PF_UNCOMPRESSED && cap == 65);
    CHECK(p->value == (secret ? PRODUCT : SUM));
    *len = short_output ? 64 : 65;
    memcpy(buf, od_spake2_n, *len);
    return result();
}

static void run(enum od_hal_crypto_status expected)
{
    uint8_t out[65] = {0};
    calls = draws = 0;
    enum od_hal_crypto_status status = secret ?
        od_hal_crypto_spake2_secret(out, y, w, od_spake2_m) : od_hal_crypto_spake2_share(out, y, w);
    CHECK(live == 0);
    CHECK(status == expected);
    if (fail_at)
        CHECK(calls == fail_at);
    if (expected == OD_HAL_CRYPTO_OK) {
        CHECK(draws == secret);
        CHECK(!memcmp(out, od_spake2_n, sizeof(out)));
    }
}

int main(void)
{
    rng_len = 32;
    for (int i = 0; i < 2; ++i) {
        secret = i;
        run(OD_HAL_CRYPTO_OK);
        int count = calls;
        for (fail_at = 1; fail_at <= count; ++fail_at)
            run(OD_HAL_CRYPTO_ERROR);
        fail_at = 0;
        zero_sum = true;
        run(secret ? OD_HAL_CRYPTO_BAD_POINT : OD_HAL_CRYPTO_ERROR);
        zero_sum = false;
        short_output = true;
        run(OD_HAL_CRYPTO_ERROR);
        short_output = false;
    }
    zero_product = true;
    run(OD_HAL_CRYPTO_ERROR);
    zero_product = false;
    rng_fail = true;
    run(OD_HAL_CRYPTO_ERROR);
    CHECK(draws == 1);
    rng_fail = false;
    rng_len = UINT16_MAX + 1u;
    run(OD_HAL_CRYPTO_ERROR);
    CHECK(draws == 0);
    rng_len = 32;
    run(OD_HAL_CRYPTO_OK);
    return 0;
}
