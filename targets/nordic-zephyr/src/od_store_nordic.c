/* od_store_nordic.c -- see od_store_nordic.h. */
#include "od_store_nordic.h"

#include <string.h>

#include "od_carrier_nor.h"
#include "od_carrier_pins.h"
#include "od_flash_app.h"
#include "od_flash_nor.h"
#include "od_imgstore.h"
#include "od_log.h"
#include "od_store_inventory_app.h"
#include "od_store_registry.h"
#include "opendisplay_ble.h"
#include "opendisplay_protocol.h"

#if !OD_STORE_REGISTRY || !OD_CAP_STORE_INVENTORY || !OD_IMGSTORE_DECODE
#error "od_store_nordic needs the registry, inventory and the external layout decode"
#endif
#if OD_CAP_STORE_ADOPT || OD_CAP_STORE_INITIALIZE || OD_CAP_STORE_WRITE || OD_CAP_STORE_ERASE || \
	OD_CAP_STORE_DISPLAY || OD_CAP_STORE_RESET_REPORT
#error "od_store_nordic offers inventory only"
#endif

/* The approved raw areas are the whole parts: the module's 2 MiB P25Q16H and the EN04's 4 MiB
 * ZB25VQ32D. A part whose JEDEC capacity differs is not the approved one and reports UNKNOWN. */
#define MODULE_BYTES  0x200000u
#define CARRIER_BYTES 0x400000u
#define MODULE_CS     0x19u /* P0.25, od_cmd_flash.c */
#define CARRIER_CS    0x21u /* P1.01, EN04 U5 */

enum { ROUTE_MODULE = 0u, ROUTE_CARRIER = 1u };

static const od_store_binding_t s_bindings[] = {
	{ OD_STORE_NORDIC_MODULE_ID, OD_STORE_KIND_SPI_NOR, ROUTE_MODULE, 0u, MODULE_CS, 0u,
	  MODULE_BYTES },
	{ OD_STORE_NORDIC_CARRIER_ID, OD_STORE_KIND_SPI_NOR, ROUTE_CARRIER, 0u, CARRIER_CS, 0u,
	  CARRIER_BYTES },
};

static od_store_registry_t s_registry;
static bool s_registry_ready;

/* The legacy mount's layout parameters, which the carrier is evaluated against too. */
static uint32_t s_identity_crc;
static uint32_t s_frame_bytes;

/* Never zero once issued, never reissued in this boot. */
static uint64_t s_last_proof;

/* identified: the approved part answered with its JEDEC bytes. proof: and the layout mounted. */
static struct {
	bool identified;
	uint64_t proof;
	uint8_t jedec[3];
	od_imgstore_inspection_t inspected;
} s_module;

static struct {
	bool valid;
	bool identified;
	uint64_t proof;
	uint8_t jedec[3];
	uint8_t prefix[OD_IMGSTORE_PREFIX_SIZE];
	od_imgstore_info_t geometry;
} s_carrier;

static uint8_t s_open_id = OD_STORE_ID_NONE;

static uint64_t next_proof(void)
{
	return ++s_last_proof;
}

static void carrier_retire(void)
{
	memset(&s_carrier, 0, sizeof s_carrier);
}

static uint32_t jedec_capacity(const uint8_t id[3])
{
	return id[2] >= 0x10u && id[2] <= 0x18u ? 1uL << id[2] : 0u;
}

void od_store_nordic_reload(uint32_t identity_crc, uint32_t frame_bytes)
{
	s_identity_crc = identity_crc;
	s_frame_bytes = frame_bytes;
	memset(&s_module, 0, sizeof s_module);
	carrier_retire();
	od_store_inventory_invalidate_bindings();
}

bool od_store_nordic_mount(const od_hal_spi_pins_t *pins, uint32_t identity_crc,
			   uint32_t frame_bytes)
{
	const od_store_info_t *info = od_imgstore_status();
	od_flash_nor_info_t nor = { 0 };
	uint8_t prefix[OD_IMGSTORE_PREFIX_SIZE];
	od_imgstore_info_t geometry;
	od_imgstore_inspection_t inspected = OD_IMGSTORE_INSPECT_UNREADABLE;
	const bool mounted = od_imgstore_mount_existing(pins, identity_crc, frame_bytes, true);

	if (mounted) {
		nor = *od_flash_nor_info();
		inspected = OD_IMGSTORE_INSPECT_COMPATIBLE;
	} else if (frame_bytes != 0u && od_flash_nor_init(pins, &nor)) {
		/* JEDEC and the prefix only; od_flash_nor_deinit() puts the part back to sleep. */
		if (od_flash_nor_read(0u, prefix, sizeof prefix)) {
			inspected = od_imgstore_decode_prefix(od_span_make(prefix, sizeof prefix),
							      nor.size_bytes, identity_crc, frame_bytes,
							      &geometry);
		}
		od_flash_nor_deinit();
	}
	od_store_nordic_reload(identity_crc, frame_bytes);
	if (frame_bytes == 0u || !nor.present || nor.size_bytes != MODULE_BYTES
	    || inspected == OD_IMGSTORE_INSPECT_UNREADABLE) {
		return mounted;
	}
	s_module.identified = true;
	s_module.inspected = inspected;
	s_module.jedec[0] = nor.manufacturer;
	s_module.jedec[1] = nor.mem_type;
	s_module.jedec[2] = nor.capacity_code;
	if (mounted && info->capacity == nor.size_bytes) {
		s_module.proof = next_proof();
	}
	od_log_info("store %u: module %02X %02X %02X, %u bytes, layout %u",
		    (unsigned)OD_STORE_NORDIC_MODULE_ID, (unsigned)nor.manufacturer,
		    (unsigned)nor.mem_type, (unsigned)nor.capacity_code, (unsigned)nor.size_bytes,
		    (unsigned)inspected);
	return mounted;
}

bool od_store_nordic_identity(uint8_t id, uint8_t jedec[3], uint32_t *capacity)
{
	if (id == OD_STORE_NORDIC_MODULE_ID && s_module.identified) {
		memcpy(jedec, s_module.jedec, 3u);
		*capacity = MODULE_BYTES;
		return true;
	}
	if (id == OD_STORE_NORDIC_CARRIER_ID && (s_carrier.valid || s_carrier.identified)) {
		memcpy(jedec, s_carrier.jedec, 3u);
		*capacity = CARRIER_BYTES;
		return true;
	}
	return false;
}

const od_store_registry_t *od_store_inventory_app_registry(void)
{
	if (!s_registry_ready) {
		s_registry_ready = od_store_registry_init(&s_registry, s_bindings,
							  sizeof s_bindings / sizeof s_bindings[0],
							  OD_STORE_NORDIC_MODULE_ID);
	}
	return s_registry_ready ? &s_registry : NULL;
}

static void readable(od_store_inventory_snapshot_t *out, uint64_t proof, const od_store_info_t *g,
		     uint32_t region)
{
	out->proof = proof;
	out->state = OD_STORE_STATE_READ_ONLY;
	out->flags = OD_STORE_FLAG_SLOT_LIST;
	out->slot_count = g->slot_count;
	out->frame_bytes = s_frame_bytes;
	out->stride_bytes = g->slot_stride;
	out->region_bytes = region;
	out->erase_bytes = OD_NOR_SECTOR_SIZE;
}

/* A layout that is not this config's: FOREIGN or INCOMPATIBLE from the prefix. Anything else,
 * an erased prefix included, is too little evidence: BLANK needs the whole region read. The
 * part's verified capacity is reported in every case. */
static void unreadable(od_store_inventory_snapshot_t *out, od_imgstore_inspection_t inspected,
		       uint32_t region)
{
	switch (inspected) {
	case OD_IMGSTORE_INSPECT_FOREIGN:
		out->state = OD_STORE_STATE_FOREIGN;
		break;
	case OD_IMGSTORE_INSPECT_CORRUPT:
	case OD_IMGSTORE_INSPECT_UNSUPPORTED_VERSION:
	case OD_IMGSTORE_INSPECT_MISMATCH:
		out->state = OD_STORE_STATE_INCOMPATIBLE;
		break;
	default:
		out->state = OD_STORE_STATE_UNKNOWN;
		break;
	}
	out->region_bytes = region;
	out->erase_bytes = OD_NOR_SECTOR_SIZE;
}

static void module_snapshot(od_store_inventory_snapshot_t *out)
{
	const od_store_info_t *info = od_imgstore_status();

	out->location = OD_STORE_LOCATION_MODULE;
	out->state = OD_STORE_STATE_UNKNOWN;
	if (s_module.proof != 0u) {
		/* A mounted layout that has since been unmounted proves nothing now. */
		if (info->mounted) {
			readable(out, s_module.proof, info, MODULE_BYTES);
		}
	} else if (s_module.identified) {
		unreadable(out, s_module.inspected, MODULE_BYTES);
	}
}

/* The restore's identity, then the prefix, in an open session. */
static bool carrier_read_evidence(uint8_t jedec[3], uint8_t prefix[OD_IMGSTORE_PREFIX_SIZE])
{
	return od_carrier_nor_identity(jedec) && jedec_capacity(jedec) == CARRIER_BYTES
	       && od_carrier_nor_read(0u, prefix, OD_IMGSTORE_PREFIX_SIZE);
}

static uint8_t carrier_snapshot(od_store_inventory_snapshot_t *out)
{
	const struct od_board_carrier_nor *nor = od_carrier_pins_declared(opendisplay_get_global_config());
	uint8_t jedec[3];
	uint8_t prefix[OD_IMGSTORE_PREFIX_SIZE];
	od_imgstore_info_t geometry;
	od_imgstore_inspection_t inspected;
	bool read;

	out->location = OD_STORE_LOCATION_CARRIER;
	out->state = OD_STORE_STATE_ABSENT;
	if (nor == NULL) {
		carrier_retire();
		return 0u;
	}
	if (s_carrier.valid) {
		readable(out, s_carrier.proof, &s_carrier.geometry, CARRIER_BYTES);
		return 0u;
	}
	out->state = OD_STORE_STATE_UNKNOWN;
	if (s_frame_bytes == 0u) {
		return 0u;
	}
	carrier_retire();
	switch (od_carrier_nor_state()) {
	case OD_CARRIER_NOR_CLOSED:
		break;
	case OD_CARRIER_NOR_FAULTED:
		return 0u;
	default:
		/* Another session, or a recovery holding the rail: nothing coherent to read now. */
		return OD_ERR_STORE_BUSY;
	}
	if (od_carrier_nor_open() != OD_CARRIER_NOR_OK) {
		/* No answer, a rail refusal or a part left busy: not evidence of absence. */
		return 0u;
	}
	read = carrier_read_evidence(jedec, prefix);
	if (!od_carrier_nor_close() || !read) {
		return 0u;
	}
	inspected = od_imgstore_decode_prefix(od_span_make(prefix, sizeof prefix), CARRIER_BYTES,
					      s_identity_crc, s_frame_bytes, &geometry);
	memcpy(s_carrier.jedec, jedec, sizeof jedec);
	if (inspected != OD_IMGSTORE_INSPECT_COMPATIBLE) {
		s_carrier.identified = true;
		unreadable(out, inspected, CARRIER_BYTES);
		return 0u;
	}
	s_carrier.valid = true;
	s_carrier.proof = next_proof();
	memcpy(s_carrier.prefix, prefix, sizeof prefix);
	s_carrier.geometry = geometry;
	od_log_info("store %u: carrier %02X %02X %02X, %u slots", (unsigned)OD_STORE_NORDIC_CARRIER_ID,
		    (unsigned)jedec[0], (unsigned)jedec[1], (unsigned)jedec[2],
		    (unsigned)geometry.slot_count);
	readable(out, s_carrier.proof, &geometry, CARRIER_BYTES);
	return 0u;
}

uint8_t od_store_inventory_app_snapshot(const od_store_binding_t *binding,
					od_store_inventory_snapshot_t *out)
{
	memset(out, 0, sizeof *out);
	if (binding->id == OD_STORE_NORDIC_MODULE_ID) {
		module_snapshot(out);
		return 0u;
	}
	if (binding->id == OD_STORE_NORDIC_CARRIER_ID) {
		return carrier_snapshot(out);
	}
	return OD_ERR_STORE_UNKNOWN_STORE;
}

uint8_t od_store_inventory_app_open(const od_store_binding_t *binding, uint64_t proof)
{
	uint8_t jedec[3];
	uint8_t prefix[OD_IMGSTORE_PREFIX_SIZE];

	if (s_open_id != OD_STORE_ID_NONE) {
		return OD_ERR_STORE_BUSY;
	}
	if (binding->id == OD_STORE_NORDIC_MODULE_ID) {
		if (proof == 0u || proof != s_module.proof || !od_imgstore_status()->mounted) {
			return OD_ERR_STORE_STALE;
		}
		if (od_store_storing()) {
			return OD_ERR_STORE_BUSY;
		}
		od_flash_store_wake();
		s_open_id = OD_STORE_NORDIC_MODULE_ID;
		return 0u;
	}
	if (binding->id != OD_STORE_NORDIC_CARRIER_ID) {
		return OD_ERR_STORE_UNKNOWN_STORE;
	}
	if (!s_carrier.valid || proof != s_carrier.proof) {
		return OD_ERR_STORE_STALE;
	}
	if (od_carrier_nor_open() != OD_CARRIER_NOR_OK) {
		carrier_retire();
		return OD_ERR_STORE_STALE;
	}
	/* Every session restores the part: the same part has the same identity and layout bytes. */
	if (!carrier_read_evidence(jedec, prefix) || memcmp(jedec, s_carrier.jedec, sizeof jedec) != 0
	    || memcmp(prefix, s_carrier.prefix, sizeof prefix) != 0) {
		(void)od_carrier_nor_close();
		carrier_retire();
		return OD_ERR_STORE_STALE;
	}
	s_open_id = OD_STORE_NORDIC_CARRIER_ID;
	return 0u;
}

bool od_store_inventory_app_slot(uint8_t index, od_store_slot_t *out)
{
	uint8_t header[OD_IMGSTORE_SLOT_HEADER_SIZE];

	if (s_open_id == OD_STORE_NORDIC_MODULE_ID) {
		return od_store_slot(index, out);
	}
	if (s_open_id != OD_STORE_NORDIC_CARRIER_ID || index >= s_carrier.geometry.slot_count) {
		return false;
	}
	return od_carrier_nor_read(od_imgstore_slot_address(&s_carrier.geometry, index), header,
				   sizeof header)
	       && od_imgstore_decode_slot(&s_carrier.geometry, od_span_make(header, sizeof header),
					  out);
}

/* Not offered: this target has no indexed 0x004E. */
bool od_store_inventory_app_detail(uint8_t index, uint8_t out[OD_STORE_INDEX_DETAIL_SIZE])
{
	(void)index;
	(void)out;
	return false;
}

uint8_t od_store_inventory_app_close(void)
{
	const uint8_t id = s_open_id;

	s_open_id = OD_STORE_ID_NONE;
	if (id == OD_STORE_NORDIC_MODULE_ID) {
		od_flash_store_sleep();
	} else if (id == OD_STORE_NORDIC_CARRIER_ID && !od_carrier_nor_close()) {
		/* Recovery holds the rail; the next INFO re-reads the part under a new proof. */
		carrier_retire();
		return OD_ERR_STORE_IO;
	}
	return 0u;
}
