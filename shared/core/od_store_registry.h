#ifndef OD_STORE_REGISTRY_H
#define OD_STORE_REGISTRY_H

#include "od_caps.h"

#if OD_STORE_REGISTRY
#include <stddef.h>
#include <stdint.h>

#include "od_store.h"

#ifdef __cplusplus
extern "C" {
#endif

enum {
    OD_STORE_KIND_INTERNAL = 1,
    OD_STORE_KIND_SPI_NOR,
    OD_STORE_KIND_SD
};

enum {
    OD_STORE_ID_NONE = 0xff,
    OD_STORE_CS_NONE = 0xff,
    OD_STORE_REGISTRY_MAX = 4
};

typedef struct {
    uint8_t store_id;
    uint8_t slot;
} od_store_ref_t;

typedef struct {
    uint8_t id;          /* Stable board location, independent of media presence. */
    uint8_t kind;
    uint8_t route;       /* Target adapter route within this kind. */
    uint8_t device;      /* Physical chip for internal regions. */
    uint8_t chip_select; /* Board-global physical line for SPI bindings. */
    uint32_t offset;     /* Start of the approved raw area on the chip. */
    uint32_t length;     /* Zero for a platform-located internal partition or SD. */
} od_store_binding_t;

typedef struct {
    const od_store_binding_t *bindings;
    size_t count;
    uint8_t legacy_id;
#if OD_STORE_CONFIG_BINDINGS
    od_store_binding_t configured[OD_STORE_REGISTRY_MAX];
#endif
} od_store_registry_t;

/* Zero-initialize the registry. The descriptor table must remain immutable and alive
 * while registered. Invalid tables leave the existing registry intact. An SD socket
 * with target-configured pins uses OD_STORE_CS_NONE and must be the only SPI binding. */
bool od_store_registry_init(od_store_registry_t *registry, const od_store_binding_t *bindings,
                            size_t count, uint8_t legacy_id);
#if OD_STORE_CONFIG_BINDINGS
/* Select additional descriptors from 0xB6. The target qualifies a stable approved
 * catalogue for the actual board variant and candidate config. Check every storage
 * signal and rail against legacy storage and other GPIO users such as displays,
 * buttons and LEDs. Include target pin decoding, unused-pin values and arbitration.
 *
 * A refused candidate leaves the registry intact. If validation fails on committed
 * bytes at boot or reload, publish only the current implicit endpoints before
 * allowing store access. Pass an empty span to publish the implicit endpoints.
 *
 * Serialize with registry readers and copy out any descriptors that must outlive a
 * reload. A registry populated this way has a fixed address. */
bool od_store_registry_reload(od_store_registry_t *registry, const od_store_binding_t *implicit,
                              size_t implicit_count, uint8_t legacy_id,
                              const od_store_binding_t *approved, size_t approved_count,
                              od_span_t config);

/* Implement with the same candidate checks as reload, without publishing the
 * candidate or acquiring hardware. Called before writing the config record. */
bool od_store_app_admit_bindings(od_span_t config);
#endif

const od_store_binding_t *od_store_registry_find(const od_store_registry_t *registry, uint8_t id);
/* Legacy selection is independent of the selected medium's availability. */
const od_store_binding_t *od_store_registry_legacy(const od_store_registry_t *registry);

/* Check addressing against the caller's current status for the same store. The caller
 * owns access and media continuity across the status check and the operation. */
const od_store_binding_t *od_store_registry_resolve(const od_store_registry_t *registry,
                                                  od_store_ref_t ref, uint8_t status_id,
                                                  const od_store_info_t *info);

#ifdef __cplusplus
}
#endif
#endif /* OD_STORE_REGISTRY */
#endif /* OD_STORE_REGISTRY_H */
