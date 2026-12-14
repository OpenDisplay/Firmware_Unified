#include "od_store_adopt.h"

#include <stdint.h>
#include <string.h>

#if OD_STORE_RECORDS
#include "opendisplay_protocol.h"

uint8_t od_store_mutation_guard(const od_store_records_t *records,
                                const od_store_evidence_t *evidence, uint64_t expected_nonce)
{
    if (!od_store_records_evidence_valid(evidence)) {
        return OD_ERR_STORE_STALE;
    }
    if (records == NULL) {
        return OD_ERR_STORE_RECOVERY;
    }
    uint64_t nonce;
    switch (od_store_records_lookup(records, evidence, &nonce)) {
    case OD_STORE_RECORD_ADOPTED:
        return expected_nonce == nonce ? 0u : OD_ERR_STORE_STALE;
    case OD_STORE_RECORD_UNADOPTED:
        return OD_ERR_STORE_FORBIDDEN;
    default:
        return OD_ERR_STORE_RECOVERY;
    }
}

#if OD_CAP_STORE_ADOPT
static uint8_t record_error(od_store_record_result_t result)
{
    switch (result) {
    case OD_STORE_RECORD_OK:
        return 0u;
    case OD_STORE_RECORD_RECOVERY:
        return OD_ERR_STORE_RECOVERY;
    case OD_STORE_RECORD_CONFLICT:
        return OD_ERR_STORE_CONFLICT;
    case OD_STORE_RECORD_CAPACITY:
        return OD_ERR_STORE_CAPACITY;
    case OD_STORE_RECORD_STALE:
    case OD_STORE_RECORD_UNPROVEN:
        return OD_ERR_STORE_STALE;
    default:
        return OD_ERR_STORE_IO;
    }
}

uint8_t od_store_adopt(const od_store_binding_t *binding, uint64_t proof, bool token_available,
                       bool reply_fits, uint64_t *new_proof, bool *uncertain)
{
    *new_proof = 0u;
    *uncertain = false;
    od_store_adopt_lease_t lease = { 0 };
    uint64_t nonce = 0u;
    uint8_t error = od_store_adopt_app_open(binding, proof, &lease);
    if (error != 0u) {
        return error;
    }

    const od_store_evidence_t *evidence = &lease.evidence;
    const uint8_t backend = binding->kind == OD_STORE_KIND_SD ?
                            OD_STORE_BACKEND_SD : OD_STORE_BACKEND_RAW;
    if (!od_store_records_evidence_valid(evidence) || evidence->id != binding->id ||
        evidence->backend != backend ||
        (binding->length != 0u &&
         (evidence->start != binding->offset || evidence->length != binding->length))) {
        error = OD_ERR_STORE_STALE;
        goto cleanup;
    }
    if (lease.records == NULL || lease.next_proof == 0u || lease.next_proof == proof) {
        error = OD_ERR_STORE_IO;
        goto cleanup;
    }
    const od_store_record_result_t load = od_store_records_load(lease.records);
    error = od_store_adopt_app_recheck(binding, proof);
    if (error != 0u) {
        goto cleanup;
    }
    error = record_error(load);
    if (error != 0u) {
        goto cleanup;
    }
    const od_store_record_result_t check = od_store_records_adopt_check(lease.records, evidence);
    error = check == OD_STORE_RECORD_UNPROVEN ? OD_ERR_STORE_UNSUPPORTED : record_error(check);
    if (error != 0u) {
        goto cleanup;
    }
    if (!token_available) {
        error = OD_ERR_STORE_CAPACITY;
        goto cleanup;
    }
    if (!reply_fits) {
        error = OD_ERR_STORE_MTU;
        goto cleanup;
    }
    error = record_error(od_store_records_adopt(lease.records, evidence, &nonce));
    *uncertain = error == OD_ERR_STORE_IO;
    if (error == 0u) {
        *new_proof = lease.next_proof;
    }

cleanup:
    od_store_adopt_app_finish(binding, nonce, *uncertain || error == OD_ERR_STORE_STALE);
    return error;
}
#endif /* OD_CAP_STORE_ADOPT */

#if OD_CAP_STORE_INITIALIZE
/* Medium and bounds: a change means the reference itself no longer holds. */
static bool same_medium(const od_store_evidence_t *a, const od_store_evidence_t *b)
{
    return a->capacity == b->capacity && a->start == b->start && a->length == b->length &&
           a->id == b->id && a->backend == b->backend && a->proven == b->proven &&
           memcmp(a->identity, b->identity, sizeof a->identity) == 0;
}

/* Layout, format sector, recovery record and config: what the owner consented to change. */
static bool same_consent(const od_store_initialize_pin_t *pin,
                         const od_store_initialize_lease_t *lease)
{
    return pin->evidence.layout == lease->evidence.layout &&
           pin->evidence.compatible == lease->evidence.compatible &&
           memcmp(pin->snapshot, lease->snapshot, sizeof pin->snapshot) == 0;
}

/* Re-prove the reference and admit the durable record under the open lease. Returns a wire
 * error, or zero with *capacity_short reported separately because capacity ranks after the
 * confirmation check. */
static uint8_t initialize_admit(const od_store_binding_t *binding, uint64_t proof,
                                const od_store_initialize_lease_t *lease,
                                const od_store_evidence_t *pinned, bool *capacity_short)
{
    const od_store_evidence_t *evidence = &lease->evidence;
    *capacity_short = false;
    /* The medium is compared before the journal, whose entries are keyed by that medium. */
    if (!od_store_records_evidence_valid(evidence) || evidence->id != binding->id ||
        evidence->backend != OD_STORE_BACKEND_RAW || !evidence->compatible ||
        (binding->length != 0u &&
         (evidence->start != binding->offset || evidence->length != binding->length)) ||
        (pinned != NULL && !same_medium(pinned, evidence))) {
        return OD_ERR_STORE_STALE;
    }
    if (lease->records == NULL || lease->next_proof == 0u || lease->next_proof == proof) {
        return OD_ERR_STORE_IO;
    }
    uint8_t error = record_error(od_store_records_load(lease->records));
    if (error != 0u) {
        return error;
    }
    uint32_t retire_bytes, commit_bytes;
    const od_store_record_result_t check =
        od_store_records_initialize_check(lease->records, evidence, &retire_bytes, &commit_bytes);
    if (check == OD_STORE_RECORD_CAPACITY ||
        (check == OD_STORE_RECORD_OK &&
         !od_store_initialize_app_reserve(binding, retire_bytes, commit_bytes))) {
        *capacity_short = true;
        return 0u;
    }
    return record_error(check);
}

uint8_t od_store_initialize_prepare(const od_store_binding_t *binding, uint64_t proof,
                                    bool token_available, bool reply_fits,
                                    od_store_initialize_pin_t *out)
{
    od_store_initialize_lease_t lease = { 0 };
    bool capacity_short;
    uint8_t error = od_store_initialize_app_open(binding, proof, &lease);
    if (error != 0u) {
        return error;
    }
    error = initialize_admit(binding, proof, &lease, NULL, &capacity_short);
    if (error == 0u && (capacity_short || !token_available)) {
        error = OD_ERR_STORE_CAPACITY;
    }
    if (error == 0u && !reply_fits) {
        error = OD_ERR_STORE_MTU;
    }
    if (error == 0u) {
        out->evidence = lease.evidence;
        memcpy(out->snapshot, lease.snapshot, sizeof out->snapshot);
    }
    od_store_initialize_app_finish(binding, 0u, error == OD_ERR_STORE_STALE);
    return error;
}

uint8_t od_store_initialize_confirm(const od_cmd_ctx_t *ctx, const od_store_binding_t *binding,
                                    uint64_t proof, const od_store_initialize_pin_t *prepared,
                                    bool token_valid, bool token_available, bool reply_fits,
                                    uint64_t *new_proof, bool *uncertain)
{
    *new_proof = 0u;
    *uncertain = false;
    od_store_initialize_lease_t lease = { 0 };
    uint64_t nonce = 0u;
    bool capacity_short;
    uint8_t error = od_store_initialize_app_open(binding, proof, &lease);
    if (error != 0u) {
        return error;
    }
    error = initialize_admit(binding, proof, &lease, prepared != NULL ? &prepared->evidence : NULL,
                             &capacity_short);
    if (error != 0u) {
        goto cleanup;
    }
    if (prepared == NULL || !token_valid || !same_consent(prepared, &lease)) {
        error = OD_ERR_STORE_CONFIRMATION;
        goto cleanup;
    }
    if (capacity_short || !token_available) {
        error = OD_ERR_STORE_CAPACITY;
        goto cleanup;
    }
    if (!reply_fits) {
        error = OD_ERR_STORE_MTU;
        goto cleanup;
    }
    error = od_store_initialize_app_recheck(binding, proof);
    if (error != 0u) {
        goto cleanup;
    }
    /* Authority must still hold at the first durable write, not only at admission. */
    if (!od_store_initialize_authorized(ctx)) {
        error = OD_ERR_STORE_CONFIRMATION;
        goto cleanup;
    }

    /* From here metadata or media may change. Any failure leaves the outcome for read-only
     * rediscovery and fresh consent. The earlier incarnation is retired before any erase, so a
     * cut can never leave media that matches its nonce. */
    *uncertain = true;
    if (record_error(od_store_records_initialize_begin(lease.records, &lease.evidence)) == 0u &&
        od_store_initialize_app_format(binding, &lease) == 0u &&
        record_error(od_store_records_initialize(lease.records, &lease.evidence, &nonce)) == 0u) {
        *uncertain = false;
        *new_proof = lease.next_proof;
    } else {
        error = OD_ERR_STORE_IO;
        nonce = 0u;
    }

cleanup:
    od_store_initialize_app_finish(binding, nonce, *uncertain || error == OD_ERR_STORE_STALE);
    return error;
}
#endif /* OD_CAP_STORE_INITIALIZE */
#endif /* OD_STORE_RECORDS */
