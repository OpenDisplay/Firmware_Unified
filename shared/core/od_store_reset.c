#include "od_store_reset.h"

#if OD_STORE_FACTORY_RESET

#include "od_log.h"
#include "opendisplay_protocol.h"

#if OD_CAP_STORE_RESET_REPORT
#include "od_store_inventory_app.h"
#endif

#if OD_CAP_STORE_RESET_RETRY || OD_CAP_STORE_RETIRE
#include <string.h>

#include "od_sec2.h"
#include "od_sec2_app.h"
#endif

static od_store_records_t s_records;

static od_store_record_result_t load_report(od_store_record_report_t *report)
{
    const od_store_record_result_t result = od_store_records_load(&s_records);
    return result == OD_STORE_RECORD_OK ? od_store_records_report(&s_records, report) : result;
}

od_store_record_result_t od_store_reset_begin(void)
{
    od_store_evidence_t implicit[OD_STORE_RECORD_ACTIVE_MAX] = {0};
    size_t count = 0u;

    if (!od_store_reset_app_acquire()) {
        return OD_STORE_RECORD_IO;
    }
    od_store_record_result_t result = od_store_records_load(&s_records);
    if (result != OD_STORE_RECORD_OK) {
        goto cleanup;
    }
    if (od_store_reset_app_inventory(implicit, &count) != 0u) {
        result = OD_STORE_RECORD_UNPROVEN;
        goto cleanup;
    }
    if (count > OD_STORE_RECORD_ACTIVE_MAX) {
        result = OD_STORE_RECORD_CAPACITY;
        goto cleanup;
    }
    for (size_t i = 0; i < count; ++i) {
        if (od_store_records_implicit_replacement(&s_records, &implicit[i])) {
            result = OD_STORE_RECORD_RECOVERY;
            goto cleanup;
        }
    }
    result = od_store_records_reset_begin(&s_records, implicit, count);

cleanup:
    od_store_reset_app_release();
    return result;
}

static bool failed_outcome(uint8_t outcome)
{
    return outcome >= OD_STORE_RESET_ABSENT && outcome <= OD_STORE_RESET_METADATA;
}

/* The current location is independently selected. A mismatch never grants write authority. */
static uint8_t find_medium(uint64_t epoch, uint16_t index, const od_store_record_item_t *entry,
                           od_store_evidence_t *current, bool *present, bool *absent)
{
    uint8_t outcome = OD_STORE_RESET_ABSENT;
    bool uncertain = false;
    *present = false;
    *absent = false;
    for (size_t i = 0; i < UINT8_MAX; ++i) {
        *current = (od_store_evidence_t){0};
        const uint8_t probe = od_store_reset_app_probe(i, current);
        if (probe == OD_STORE_RESET_SCAN_END) {
            *absent = !uncertain && !*present;
            return outcome;
        }
        if (current->backend != OD_STORE_BACKEND_RAW && current->backend != OD_STORE_BACKEND_SD) {
            uncertain = true;
            if (outcome == OD_STORE_RESET_ABSENT) {
                outcome = OD_STORE_RESET_UNPROVEN;
            }
            continue;
        }
        if (current->backend != entry->backend) {
            continue;
        }
        if (probe == OD_STORE_RESET_PENDING) {
            const od_store_reset_match_t match =
                od_store_records_reset_match(&s_records, epoch, index, current);
            if (match == OD_STORE_RESET_MATCH_EXACT) {
                *present = true;
                return epoch != UINT64_MAX ? OD_STORE_RESET_PENDING : OD_STORE_RESET_METADATA;
            }
            *present |= match == OD_STORE_RESET_MATCH_MEDIUM;
            uncertain |= match == OD_STORE_RESET_MATCH_UNKNOWN;
            if ((current->id == entry->id || *present || uncertain) &&
                outcome == OD_STORE_RESET_ABSENT) {
                outcome = OD_STORE_RESET_UNPROVEN;
            }
        } else if (probe != OD_STORE_RESET_ABSENT) {
            uncertain = true;
            if (current->id == entry->id && failed_outcome(probe)) {
                outcome = probe;
            } else if (outcome == OD_STORE_RESET_ABSENT) {
                outcome = OD_STORE_RESET_UNPROVEN;
            }
        }
    }
    return OD_STORE_RESET_UNPROVEN;
}

static uint8_t scrub(uint64_t epoch, uint16_t index, const od_store_record_item_t *entry,
                     od_store_evidence_t *verified)
{
    bool present, absent;
    uint8_t outcome = find_medium(epoch, index, entry, verified, &present, &absent);
    if (outcome == OD_STORE_RESET_PENDING) {
        outcome = od_store_reset_app_scrub(verified);
    }
    return outcome == OD_STORE_RESET_VERIFIED || failed_outcome(outcome) ?
           outcome : OD_STORE_RESET_UNPROVEN;
}

od_store_record_result_t od_store_reset_finish(bool physical, bool require_intent,
                                               bool *incomplete)
{
    od_store_record_report_t report;
    od_store_record_result_t result = load_report(&report);
    *incomplete = false;
    if (result != OD_STORE_RECORD_OK || report.epoch == 0u) {
        return result == OD_STORE_RECORD_OK && require_intent ? OD_STORE_RECORD_RECOVERY : result;
    }
    if ((report.flags & OD_STORE_REPORT_IN_PROGRESS) != 0u) {
        const bool held = physical && od_store_reset_app_acquire();
        if (physical && !held) {
            od_log_warn("factory reset: store ownership unavailable");
        }
        od_store_record_result_t publication_failure = OD_STORE_RECORD_OK;
        for (uint16_t index = 0; held && index < report.count; ++index) {
            od_store_record_item_t entry;
            result = od_store_records_report_entry(&s_records, report.epoch, index, &entry);
            if (result != OD_STORE_RECORD_OK) {
                goto cleanup;
            }
            if (entry.outcome == OD_STORE_RESET_PENDING) {
                od_store_evidence_t verified;
                const uint8_t outcome = scrub(report.epoch, index, &entry, &verified);
                result = od_store_records_reset_record(&s_records, report.epoch, index, outcome,
                                                      false,
                                                      outcome == OD_STORE_RESET_VERIFIED ?
                                                      &verified : NULL);
                if (result != OD_STORE_RECORD_OK) {
                    /* An unconfirmed publication invalidates the workspace. Continue
                     * only if durable intent can still be read, and leave credential
                     * clearing to a boot that can finalize all remaining outcomes. */
                    publication_failure = result;
                    result = load_report(&report);
                    if (result != OD_STORE_RECORD_OK ||
                        (report.flags & OD_STORE_REPORT_IN_PROGRESS) == 0u) {
                        result = publication_failure;
                        goto cleanup;
                    }
                    continue;
                }
                result = od_store_records_report(&s_records, &report);
                if (result != OD_STORE_RECORD_OK) {
                    goto cleanup;
                }
            }
        }
        if (publication_failure != OD_STORE_RECORD_OK) {
            result = publication_failure;
            goto cleanup;
        }
        /* A power cut revokes image write authority. Remaining pending entries become
         * incomplete outcomes without opening any of their routes. */
        result = od_store_records_reset_finish(&s_records, report.epoch);
        if (result == OD_STORE_RECORD_OK) {
            result = od_store_records_report(&s_records, &report);
        }

cleanup:
        if (held) {
            od_store_reset_app_release();
        }
    }
    if (result == OD_STORE_RECORD_OK) {
        *incomplete = (report.flags & OD_STORE_REPORT_INCOMPLETE) != 0u;
    }
    return result;
}

#if OD_CAP_STORE_RESET_REPORT
static uint8_t record_error(od_store_record_result_t result)
{
    switch (result) {
    case OD_STORE_RECORD_OK:       return 0u;
    case OD_STORE_RECORD_STALE:    return OD_ERR_STORE_STALE;
    case OD_STORE_RECORD_CONFLICT: return OD_ERR_STORE_CONFLICT;
    case OD_STORE_RECORD_CAPACITY: return OD_ERR_STORE_CAPACITY;
    case OD_STORE_RECORD_RECOVERY:
    case OD_STORE_RECORD_UNPROVEN: return OD_ERR_STORE_RECOVERY;
    default:                      return OD_ERR_STORE_IO;
    }
}

uint8_t od_store_inventory_app_reset_report(uint16_t start, uint8_t capacity,
                                            od_store_reset_page_t *out)
{
    *out = (od_store_reset_page_t){0};
    od_store_record_report_t report;
    od_store_record_result_t result = load_report(&report);
    if (result != OD_STORE_RECORD_OK || report.count == 0u) {
        return record_error(result);
    }
    out->epoch = report.epoch;
    out->flags = report.flags;
    out->count = report.count;
    for (uint8_t i = 0; i < capacity && i < OD_STORE_PAGE_MAX && start + i < report.count; ++i) {
        od_store_record_item_t entry;
        result = od_store_records_report_entry(&s_records, report.epoch, (uint16_t)(start + i),
                                              &entry);
        if (result != OD_STORE_RECORD_OK) {
            return record_error(result);
        }
        out->records[i] = (od_store_reset_entry_t){entry.id, entry.backend, entry.outcome};
    }
    return 0u;
}
#endif

#if OD_CAP_STORE_RESET_RETRY || OD_CAP_STORE_RETIRE
static struct {
    od_reply_t owner;
    uint64_t epoch;
    uint32_t time;
    uint16_t index;
    uint8_t sub;
    uint8_t sid[16];
    bool valid;
} s_confirmation;

void od_store_reset_invalidate_confirmation(void)
{
    s_confirmation.valid = false;
}

static bool snapshot(const od_reply_t *owner, uint8_t sid[16], uint32_t *now)
{
    struct od_sec2_claim_mode claim;
    uint32_t remaining;
    od_sec2_app_claim_mode(&claim);
    return owner->origin == OD_ORIGIN_BLE && !claim.active &&
           od_sec2_state() == OD_SEC2_CLAIMED &&
           od_sec2_session_snapshot(owner, sid, now, &remaining);
}

static bool supported(uint8_t sub)
{
    return (OD_CAP_STORE_RESET_RETRY && sub == OD_STORE_RESET_RETRY) ||
           (OD_CAP_STORE_RETIRE && sub == OD_STORE_RETIRE);
}

static uint8_t eligible(uint64_t epoch, uint16_t index, od_store_record_item_t *entry)
{
    if (epoch == 0u || index == OD_STORE_REPORT_END) {
        return OD_ERR_STORE_MALFORMED;
    }
    od_store_record_report_t report;
    od_store_record_result_t result = load_report(&report);
    if (result != OD_STORE_RECORD_OK) {
        return record_error(result);
    }
    if (report.epoch != epoch) {
        return OD_ERR_STORE_STALE;
    }
    result = od_store_records_report_entry(&s_records, epoch, index, entry);
    if (result != OD_STORE_RECORD_OK) {
        return record_error(result);
    }
    return entry->outcome == OD_STORE_RESET_PENDING || failed_outcome(entry->outcome) ?
           0u : OD_ERR_STORE_CONFLICT;
}

bool od_store_reset_confirm(uint8_t sub, const od_reply_t *owner, uint64_t epoch, uint16_t index)
{
    od_store_record_item_t entry;
    uint8_t sid[16];
    uint32_t now;
    if (!supported(sub) || owner == NULL || !snapshot(owner, sid, &now) ||
        eligible(epoch, index, &entry) != 0u) {
        return false;
    }
    s_confirmation.owner = *owner;
    s_confirmation.epoch = epoch;
    s_confirmation.index = index;
    s_confirmation.sub = sub;
    s_confirmation.time = now;
    memcpy(s_confirmation.sid, sid, sizeof sid);
    s_confirmation.valid = true;
    return true;
}

uint8_t od_store_reset_recover_entry(uint8_t sub, const od_cmd_ctx_t *ctx,
                                     uint64_t epoch, uint16_t index, bool reply_fits)
{
    uint8_t sid[16];
    uint32_t now;
    if (ctx == NULL || !ctx->was_protected || !snapshot(&ctx->rp, sid, &now)) {
        return OD_ERR_STORE_FORBIDDEN;
    }
    if (!supported(sub)) {
        return OD_ERR_STORE_UNSUPPORTED;
    }
    od_store_record_item_t entry;
    uint8_t error = eligible(epoch, index, &entry);
    if (error != 0u) {
        return error;
    }
    if (!reply_fits) {
        return OD_ERR_STORE_MTU;
    }
    if (!snapshot(&ctx->rp, sid, &now)) {
        return OD_ERR_STORE_FORBIDDEN;
    }
    if (!s_confirmation.valid || s_confirmation.sub != sub || s_confirmation.epoch != epoch ||
        s_confirmation.index != index || !od_reply_same(&s_confirmation.owner, &ctx->rp) ||
        memcmp(s_confirmation.sid, sid, sizeof sid) != 0 ||
        now - s_confirmation.time > OD_STORE_CONFIRM_WINDOW_S * 1000u) {
        return OD_ERR_STORE_CONFIRMATION;
    }
    s_confirmation.valid = false;
    if (!od_store_reset_app_acquire()) {
        return OD_ERR_STORE_BUSY;
    }
    uint8_t admitted_sid[16];
    if (!snapshot(&ctx->rp, admitted_sid, &now) || memcmp(admitted_sid, sid, sizeof sid) != 0) {
        error = OD_ERR_STORE_FORBIDDEN;
        goto cleanup;
    }
    error = eligible(epoch, index, &entry);
    if (error != 0u) {
        goto cleanup;
    }
    od_store_evidence_t current;
#if OD_CAP_STORE_RETIRE
    if (sub == OD_STORE_RETIRE) {
        bool present, absent;
        (void)find_medium(epoch, index, &entry, &current, &present, &absent);
        error = OD_ERR_STORE_RECOVERY;
        if (present) {
            error = OD_ERR_STORE_CONFLICT;
        } else if (absent &&
                   od_store_reset_app_irretrievably_missing(epoch, index, &entry)) {
            error = record_error(od_store_records_retire(&s_records, epoch, index, true, true));
        }
        goto cleanup;
    }
#endif
    const uint8_t outcome = scrub(epoch, index, &entry, &current);
    error = record_error(od_store_records_reset_record(&s_records, epoch, index, outcome, true,
                                                      outcome == OD_STORE_RESET_VERIFIED ?
                                                      &current : NULL));
    if (error == 0u && outcome != OD_STORE_RESET_VERIFIED) {
        error = outcome == OD_STORE_RESET_ABSENT || outcome == OD_STORE_RESET_UNPROVEN ?
                OD_ERR_STORE_RECOVERY : OD_ERR_STORE_IO;
    }

cleanup:
    od_store_reset_app_release();
    return error;
}
#endif

#endif /* OD_STORE_FACTORY_RESET */
