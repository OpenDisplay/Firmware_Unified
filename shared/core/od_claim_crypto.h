#ifndef OD_CLAIM_CRYPTO_H
#define OD_CLAIM_CRYPTO_H

#include "od_span.h"
#include "bearssl_kdf.h"

/* Profile 02/01, display role. Serialize calls on the dispatch pump. The
 * controller reserves the backing store at admission, then lends a zeroed,
 * naturally aligned slot after drawing. Keep input and outputs outside
 * the slot. No other user may access the backing store while leased. */
struct od_claim_scratch {
    bool leased;
    union {
        br_sha256_context sha;
        br_hkdf_context hkdf;
        struct {
            br_hmac_key_context key;
            br_hmac_context ctx;
        } mac;
    } engine;
    struct {
        uint8_t la[8], ia[15], lb[8], ib[26];
        uint8_t lpa[8], pa[65], lpb[8], pb[65], lk[8], k[65], lw[8], w[32];
    } tt;
    union {
        uint8_t y[32];
        uint8_t confirmation[32];
    } key;
    uint8_t info[59], hash[32], aad[32], ca[32], cb[32];
};

struct od_claim_crypto {
    struct od_claim_scratch *work;
    uint32_t remaining_ms;
    uint8_t attempt, phase;
    uint8_t uid[8], h[12], d[16], digits[6];
    uint8_t owner[16];
};

enum od_claim_result {
    OD_CLAIM_CRYPTO_ERROR,
    OD_CLAIM_CRYPTO_BAD_POINT,
    OD_CLAIM_CRYPTO_MORE,
    OD_CLAIM_CRYPTO_MISMATCH,
    OD_CLAIM_CRYPTO_OK
};

bool od_claim_crypto_start(struct od_claim_crypto *c, const uint8_t uid[8], const uint8_t h[12]);
bool od_claim_crypto_prepare(struct od_claim_crypto *c, struct od_claim_scratch *work);
bool od_claim_crypto_submit(struct od_claim_crypto *c, od_span_t pa);
enum od_claim_result od_claim_crypto_step(struct od_claim_crypto *c);
enum od_claim_result od_claim_crypto_confirm(struct od_claim_crypto *c, od_span_t ca,
                                             uint8_t cb[32]);
void od_claim_crypto_abort(struct od_claim_crypto *c);

#endif
