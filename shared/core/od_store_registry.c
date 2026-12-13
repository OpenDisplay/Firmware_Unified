#include "od_store_registry.h"

#if OD_STORE_REGISTRY
#include "od_flash_nor.h"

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
    const od_store_registry_t next = {bindings, count, legacy_id};
    if (legacy_id != OD_STORE_ID_NONE && od_store_registry_find(&next, legacy_id) == NULL) {
        return false;
    }
    *registry = next;
    return true;
}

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
