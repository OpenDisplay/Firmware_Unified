#include "od_store_adopt.h"

#if OD_CAP_STORE_ADOPT
#include "opendisplay_protocol.h"

uint8_t od_store_mutation_guard(uint64_t mark_nonce, uint64_t expected_nonce)
{
    if (mark_nonce == 0u) {
        return OD_ERR_STORE_FORBIDDEN;
    }
    return mark_nonce == expected_nonce ? 0u : OD_ERR_STORE_STALE;
}

uint8_t od_store_adopt(const od_store_binding_t *binding, uint64_t proof, bool token_available,
                       bool reply_fits, uint64_t *new_proof, bool *uncertain)
{
    uint8_t mark[OD_STORE_MARK_SIZE];
    od_store_adopt_lease_t lease = { 0 };
    uint64_t nonce = 0u;

    *new_proof = 0u;
    *uncertain = false;
    uint8_t error = od_store_adopt_app_open(binding, proof, &lease);
    if (error != 0u) {
        return error;
    }
    if (lease.next_proof == 0u || lease.next_proof == proof) {
        error = OD_ERR_STORE_IO;
        goto cleanup;
    }
    error = od_store_adopt_app_recheck(binding, proof);
    if (error != 0u) {
        goto cleanup;
    }
    if (lease.live.nonce != 0u) {
        error = OD_ERR_STORE_CONFLICT;
    } else if (!lease.live.room || !token_available) {
        error = OD_ERR_STORE_CAPACITY;
    } else if (!reply_fits) {
        error = OD_ERR_STORE_MTU;
    } else if (!od_store_mark_new(lease.live.medium, lease.live.bind, mark, &nonce)) {
        error = OD_ERR_STORE_IO;
    }
    if (error != 0u) {
        nonce = 0u;
        goto cleanup;
    }
    error = od_store_adopt_app_mark(binding, mark);
    if (error != 0u) {
        *uncertain = error == OD_ERR_STORE_IO;
        nonce = 0u;
    }

cleanup:
    if (!od_store_adopt_app_finish(binding, nonce, *uncertain || error == OD_ERR_STORE_STALE)) {
        *uncertain |= nonce != 0u;
        error = OD_ERR_STORE_STALE;
    } else if (error == 0u) {
        *new_proof = lease.next_proof;
    }
    return error;
}

#if OD_CAP_STORE_INITIALIZE
uint8_t od_store_initialize(const od_cmd_ctx_t *ctx, const od_store_binding_t *binding,
                            uint64_t proof, bool state_matches, bool offered, bool scrub,
                            bool token_available, bool reply_fits, uint64_t *new_proof,
                            bool *uncertain)
{
    uint8_t mark[OD_STORE_MARK_SIZE];
    od_store_initialize_lease_t lease = { 0 };
    uint64_t nonce = 0u;

    *new_proof = 0u;
    *uncertain = false;
    uint8_t error = od_store_initialize_app_open(binding, proof, &lease);
    if (error != 0u) {
        return error;
    }
    if (lease.next_proof == 0u || lease.next_proof == proof) {
        error = OD_ERR_STORE_IO;
    } else if (!state_matches) {
        error = OD_ERR_STORE_CONFLICT;
    } else if (!offered) {
        error = OD_ERR_STORE_CONFIRMATION;
    } else if (!token_available) {
        error = OD_ERR_STORE_CAPACITY;
    } else if (!reply_fits) {
        error = OD_ERR_STORE_MTU;
    } else {
        error = od_store_initialize_app_recheck(binding, proof);
    }
    if (error != 0u) {
        goto cleanup;
    }
    /* Authority must still hold at the first write, not only at admission. */
    if (!od_store_initialize_authorized(ctx)) {
        error = OD_ERR_STORE_FORBIDDEN;
        goto cleanup;
    }
    if (!od_store_mark_new(lease.medium, lease.bind, mark, &nonce)) {
        error = OD_ERR_STORE_IO;
        goto cleanup;
    }

    /* From here the medium may change. Any failure leaves the outcome for read-only
     * rediscovery and fresh consent: the format sector is erased first, so a cut leaves no
     * earlier mark behind. */
    *uncertain = true;
#if OD_STORE_INITIALIZE_GUARD
    lease.ctx = ctx;
#endif
    error = od_store_initialize_app_format(binding, &lease, scrub, mark);
#if OD_STORE_INITIALIZE_GUARD
    if (error == OD_ERR_STORE_FORBIDDEN) {
        *uncertain = false;
        goto cleanup;
    }
#endif
    if (error != 0u) {
        error = OD_ERR_STORE_IO;
        nonce = 0u;
    }

cleanup:
    if (error != 0u) {
        nonce = 0u;
    }
    if (!od_store_initialize_app_finish(binding, nonce, error != 0u &&
                                        (*uncertain || error == OD_ERR_STORE_STALE))) {
        error = OD_ERR_STORE_STALE;
    } else if (error == 0u) {
        *uncertain = false;
        *new_proof = lease.next_proof;
    }
    return error;
}
#endif /* OD_CAP_STORE_INITIALIZE */
#endif /* OD_CAP_STORE_ADOPT */
