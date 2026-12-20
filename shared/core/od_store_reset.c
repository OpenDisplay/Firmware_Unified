#include "od_store_reset.h"

#if OD_STORE_FACTORY_RESET

#include "od_flash_nor.h"
#include "od_log.h"
#include "od_store_inventory_app.h"

/* Format sector first: once it reads erased, no layout or mark survives even if a later sector
 * of the region fails. */
static bool erase_store(const od_store_binding_t *binding)
{
    uint32_t region = 0u;
    bool ok;

    if (!od_store_reset_app_open(binding, &region)) {
        od_log_warn("factory reset: store %u not proven, left as it is", (unsigned)binding->id);
        return false;
    }
    ok = region >= OD_NOR_SECTOR_SIZE && region % OD_NOR_SECTOR_SIZE == 0u &&
         od_store_reset_app_erase(0u) && od_store_reset_app_erased(0u, OD_NOR_SECTOR_SIZE);
    if (!ok) {
        od_log_error("factory reset: store %u format sector not erased", (unsigned)binding->id);
    }
    for (uint32_t offset = OD_NOR_SECTOR_SIZE; region % OD_NOR_SECTOR_SIZE == 0u && offset < region;
         offset += OD_NOR_SECTOR_SIZE) {
        if (!od_store_reset_app_erase(offset) ||
            !od_store_reset_app_erased(offset, OD_NOR_SECTOR_SIZE)) {
            ok = false;
        }
    }
    od_store_reset_app_close();
    return ok;
}

unsigned od_store_reset_run(void)
{
    const od_store_registry_t *registry;
    unsigned failed = 0u;

    if (!od_store_reset_app_acquire()) {
        od_log_error("factory reset: store ownership unavailable");
        return 1u;
    }
    registry = od_store_inventory_app_registry();
    for (size_t i = 0u; registry != NULL && i < registry->count; ++i) {
        const od_store_binding_t *binding = &registry->bindings[i];
        if (binding->kind != OD_STORE_KIND_SD && !erase_store(binding)) {
            ++failed;
        }
    }
    od_store_reset_app_release();
    return failed;
}

#endif /* OD_STORE_FACTORY_RESET */
