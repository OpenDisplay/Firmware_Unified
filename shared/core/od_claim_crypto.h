#ifndef OD_CLAIM_CRYPTO_H
#define OD_CLAIM_CRYPTO_H

#include "od_span.h"
#include "bearssl_kdf.h"

/* Profile 01/01, display role. Serialize calls on the dispatch pump. The
 * controller reserves the backing store at admission, then lends a zeroed,
 * naturally aligned slot after drawing. Keep reassembly and outputs outside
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
        uint8_t la[8], ia[7], lb[8], ib[18];
        uint8_t lpa[8], pa[65], lpb[8], pb[65], lk[8], k[65], lw[8], w[32];
    } tt;
    union {
        uint8_t y[32];
        uint8_t confirmation[32];
        uint8_t commit[32];
    } key;
    uint8_t info[50], hash[32], aad[32], ca[32], cb[32], owner[16];
};

struct od_claim_crypto {
    struct od_claim_scratch *work;
    uint32_t t, remaining_ms;
    uint16_t draw_ms, s;
    uint8_t attempt, phase;
    uint8_t uid[8], h[8], d[16], digits[6];
    uint8_t j[32], kr[32], u[32];
};

enum od_claim_result {
    OD_CLAIM_CRYPTO_ERROR,
    OD_CLAIM_CRYPTO_MORE,
    OD_CLAIM_CRYPTO_MISMATCH,
    OD_CLAIM_CRYPTO_OK
};

/* Zero-initialize c before first use. A second start cannot displace a
 * live challenge. Draw c->digits once and send c->d on physical completion. */
bool od_claim_crypto_start(struct od_claim_crypto *c, const uint8_t uid[8], uint32_t t,
                           const uint8_t h[8], uint16_t draw_ms);

/* Record exactly the Ready lifetime sent. The controller admits and debits
 * each submission before calling share. Use the same T and Ready on retries.
 * Pump step until OK before releasing pB. Each step runs one curve operation. */
bool od_claim_crypto_share(struct od_claim_crypto *c, struct od_claim_scratch *work,
                           uint32_t remaining_ms, uint16_t s, uint8_t attempt, od_span_t pa);
enum od_claim_result od_claim_crypto_step(struct od_claim_crypto *c, uint8_t pb[65]);

/* Only MISMATCH on attempts 1 and 2 retains the challenge. No output on
 * failure is usable. The controller checks transport, link and T/S routing. */
enum od_claim_result od_claim_crypto_confirm(struct od_claim_crypto *c, od_span_t ca,
                                             uint8_t cb[32]);

/* Commit releases scratch. The storage caller must wipe owner at its last
 * use. Call receipt once on durable activation, otherwise abort. */
bool od_claim_crypto_commit(struct od_claim_crypto *c, uint8_t attempt, uint8_t action,
                            od_span_t tag, uint8_t owner[16]);
bool od_claim_crypto_receipt(struct od_claim_crypto *c, struct od_claim_scratch *work,
                             uint8_t tag[32]);
void od_claim_crypto_abort(struct od_claim_crypto *c);

#endif
