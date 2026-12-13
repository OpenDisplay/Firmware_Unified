#include "od_store_registry.h"

#if OD_STORE_REGISTRY
#include "od_flash_nor.h"

#if OD_STORE_CONFIG_BINDINGS
#include <string.h>

#include "od_config.h"
#include "od_config_asm.h"
#include "od_config_tlv.h"
#include "od_flash_record.h"
#endif

static bool valid_raw_area(const od_store_binding_t *binding)
{
    return binding->length != 0u && binding->length <= UINT32_MAX - binding->offset &&
           binding->offset % OD_NOR_SECTOR_SIZE == 0u &&
           binding->length % OD_NOR_SECTOR_SIZE == 0u;
}

static bool valid_binding(const od_store_binding_t *binding)
{
    if (binding->id == OD_STORE_ID_NONE) {
        return false;
    }
    switch (binding->kind) {
    case OD_STORE_KIND_INTERNAL:
        return (binding->offset == 0u && binding->length == 0u) || valid_raw_area(binding);
    case OD_STORE_KIND_SPI_NOR:
        return binding->chip_select != OD_STORE_CS_NONE && valid_raw_area(binding);
#if OD_STORE_REGISTRY_SD
    case OD_STORE_KIND_SD:
        return binding->offset == 0u && binding->length == 0u;
#endif
    default:
        return false;
    }
}

static bool bindings_conflict(const od_store_binding_t *a, const od_store_binding_t *b)
{
    if (a->id == b->id || (a->kind == b->kind && a->route == b->route)) {
        return true;
    }
    if (a->kind != OD_STORE_KIND_INTERNAL && b->kind != OD_STORE_KIND_INTERNAL) {
#if OD_STORE_REGISTRY_SD
        if (a->chip_select == OD_STORE_CS_NONE || b->chip_select == OD_STORE_CS_NONE) {
            return true;
        }
#endif
        return a->chip_select == b->chip_select;
    }
    if (a->kind == OD_STORE_KIND_INTERNAL && b->kind == OD_STORE_KIND_INTERNAL &&
        a->device == b->device) {
        /* An opaque partition cannot be proven disjoint on this chip. */
        return a->length == 0u || b->length == 0u ||
               (a->offset < b->offset + b->length && b->offset < a->offset + a->length);
    }
    return false;
}

bool od_store_registry_init(od_store_registry_t *registry, const od_store_binding_t *bindings,
                            size_t count, uint8_t legacy_id)
{
    if (registry == NULL || count > OD_STORE_REGISTRY_MAX || (count != 0u && bindings == NULL)) {
        return false;
    }
    for (size_t i = 0u; i < count; ++i) {
        if (!valid_binding(&bindings[i])) {
            return false;
        }
        for (size_t j = 0u; j < i; ++j) {
            if (bindings_conflict(&bindings[i], &bindings[j])) {
                return false;
            }
        }
    }
    const od_store_registry_t next = {.bindings = bindings, .count = count, .legacy_id = legacy_id};
    if (legacy_id != OD_STORE_ID_NONE && od_store_registry_find(&next, legacy_id) == NULL) {
        return false;
    }
    *registry = next;
    return true;
}

#if OD_STORE_CONFIG_BINDINGS
struct config_bindings {
    struct FlashConfig flash[OD_CONFIG_MAX_FLASH];
    size_t flash_count;
    od_span_t ids;
};

static bool collect_config_bindings(void *ctx, uint8_t id, od_span_t body)
{
    struct config_bindings *config = ctx;

    /* 0xB6 is a singleton suffix after the baseline records. */
    if (!od_span_is_empty(config->ids)) {
        return false;
    }
    if (id == OD_PKT_FLASH) {
        if (config->flash_count < OD_CONFIG_MAX_FLASH) {
            memcpy(&config->flash[config->flash_count++], body.p, sizeof config->flash[0]);
        }
    } else if (id == OD_PKT_STORE_BINDINGS) {
        od_span_t head;
        od_span_t ids;
        if (!od_span_split(body, sizeof(struct StoreBindingsHead), &head, &ids) ||
            head.p[0] != OD_STORE_BINDINGS_VERSION || ids.n != head.p[1] ||
            ids.n == 0u || ids.n > OD_STORE_BINDINGS_MAX) {
            return false;
        }
        config->ids = ids;
    }
    return true;
}

static const od_store_binding_t *approved_binding(const od_store_binding_t *approved,
                                                   size_t count, uint8_t id)
{
    const od_store_binding_t *binding = NULL;
    for (size_t i = 0u; i < count; ++i) {
        if (approved[i].id == id) {
            if (binding != NULL) {
                return NULL;
            }
            binding = &approved[i];
        }
    }
    return binding;
}

static bool legacy_pin_in_use(const struct FlashConfig *flash, uint8_t pin)
{
    if (flash == NULL || pin == OD_STORE_CS_NONE) {
        return false;
    }
    if (pin == flash->cs_pin || pin == flash->sck_pin || pin == flash->mosi_pin ||
        (pin != 0u && pin == flash->miso_pin)) {
        return true;
    }
#if OD_STORE_REGISTRY_SD
    if (flash->flash_ic_type == OD_FLASH_IC_SD_CARD) {
        return pin != 0u && (pin == flash->power_pin || pin == flash->card_detect_pin);
    }
#endif
    return pin != 0u && (pin == flash->wp_pin || pin == flash->hold_pin);
}

bool od_store_registry_reload(od_store_registry_t *registry, const od_store_binding_t *implicit,
                              size_t implicit_count, uint8_t legacy_id,
                              const od_store_binding_t *approved, size_t approved_count,
                              od_span_t config)
{
    od_store_registry_t next;
    struct config_bindings selection = {0};
    uint8_t unknown = 0u;

    if (registry == NULL || (approved_count != 0u && approved == NULL) ||
        !od_span_valid(config) || config.n > OD_CONFIG_MAX_SIZE ||
        !od_store_registry_init(&next, implicit, implicit_count, legacy_id)) {
        return false;
    }
    if (!od_span_is_empty(config) &&
        (od_config_tlv_walk(config, collect_config_bindings, &selection, NULL, &unknown) !=
             OD_CFG_TLV_OK || unknown != 0u)) {
        return false;
    }
    if (selection.ids.n > OD_STORE_REGISTRY_MAX - implicit_count ||
        (selection.ids.p != NULL &&
         selection.ids.p + selection.ids.n != config.p + config.n - OD_CFG_TLV_CRC_LEN)) {
        return false;
    }

#if OD_STORE_REGISTRY_SD
    const struct FlashConfig *sd;
    const od_sd_record_result_t sd_selection =
        od_sd_record_select(selection.flash, selection.flash_count, &sd);
    bool has_sd = sd_selection != OD_SD_RECORD_NONE;
#endif
    bool nor_conflict;
    const struct FlashConfig *nor =
        od_nor_record_select(selection.flash, selection.flash_count, &nor_conflict);
    bool added_raw = false;
    for (size_t i = 0u; i < implicit_count; ++i) {
        next.configured[i] = implicit[i];
#if OD_STORE_REGISTRY_SD
        has_sd |= implicit[i].kind == OD_STORE_KIND_SD;
#endif
    }
    for (size_t i = 0u; i < selection.ids.n; ++i) {
        const od_store_binding_t *binding =
            approved_binding(approved, approved_count, selection.ids.p[i]);
        if (binding == NULL || !valid_binding(binding)) {
            return false;
        }
        const bool raw = binding->kind != OD_STORE_KIND_SD;
        if (raw && (added_raw || binding->length == 0u)) {
            return false;
        }
        added_raw |= raw;
#if OD_STORE_REGISTRY_SD
        if (!raw && has_sd) {
            return false;
        }
        has_sd |= !raw;
#endif
        if (binding->kind != OD_STORE_KIND_INTERNAL &&
            (nor_conflict || legacy_pin_in_use(nor, binding->chip_select))) {
            return false;
        }
#if OD_STORE_REGISTRY_SD
        if (binding->kind != OD_STORE_KIND_INTERNAL &&
            (sd_selection == OD_SD_RECORD_CONFLICT || legacy_pin_in_use(sd, binding->chip_select))) {
            return false;
        }
#endif
        for (size_t j = 0u; j < next.count; ++j) {
            if (bindings_conflict(&next.configured[j], binding)) {
                return false;
            }
        }
        next.configured[next.count++] = *binding;
    }
    next.bindings = registry->configured;
    *registry = next;
    return true;
}
#endif

const od_store_binding_t *od_store_registry_find(const od_store_registry_t *registry, uint8_t id)
{
    if (registry == NULL || id == OD_STORE_ID_NONE) {
        return NULL;
    }
    for (size_t i = 0u; i < registry->count; ++i) {
        if (registry->bindings[i].id == id) {
            return &registry->bindings[i];
        }
    }
    return NULL;
}

const od_store_binding_t *od_store_registry_legacy(const od_store_registry_t *registry)
{
    return registry == NULL ? NULL : od_store_registry_find(registry, registry->legacy_id);
}

const od_store_binding_t *od_store_registry_resolve(const od_store_registry_t *registry,
                                                  od_store_ref_t ref, uint8_t status_id,
                                                  const od_store_info_t *info)
{
    if (status_id != ref.store_id || info == NULL || !info->mounted ||
        ref.slot >= OD_STORE_SLOT_MAX || ref.slot >= OD_FLASH_SLOT_COUNT_MAX ||
        ref.slot >= info->slot_count) {
        return NULL;
    }
    return od_store_registry_find(registry, ref.store_id);
}
#endif /* OD_STORE_REGISTRY */
