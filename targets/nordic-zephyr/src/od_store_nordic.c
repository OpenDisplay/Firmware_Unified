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

#ifdef CONFIG_OD_NORDIC_STORE_QUALIFIED
#define QUALIFIED 1
#if !OD_STORE_RECORDS || !OD_STORE_FACTORY_RESET || !OD_CAP_STORE_ADOPT || !OD_CAP_STORE_WRITE || \
	!OD_CAP_STORE_ERASE || !OD_CAP_STORE_DISPLAY || !OD_CAP_STORE_RESET_REPORT || \
	!OD_RAW_STORE_CONTEXTS || !OD_CAP_STORE_INITIALIZE || OD_IMGSTORE_GROUPS
#error "the qualified Nordic stores need records, reset, adopt, initialize, write, erase, display and contexts"
#endif
#include "od_rail.h"
#include "od_store_adopt.h"
#include "od_store_display.h"
#include "od_store_erase.h"
#include "od_store_reset.h"
#include "od_store_write.h"
#include "od_watchdog_app.h"
#include "od_xfer.h"
#include "opendisplay_display.h"
#if OD_STORE_ORDERED_NAV
#include "od_slideshow.h"
#endif
#else
#define QUALIFIED 0
#if OD_CAP_STORE_ADOPT || OD_CAP_STORE_INITIALIZE || OD_CAP_STORE_WRITE || OD_CAP_STORE_ERASE || \
	OD_CAP_STORE_DISPLAY || OD_CAP_STORE_RESET_REPORT
#error "od_store_nordic offers inventory only"
#endif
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

/* identified: the approved part answered with its JEDEC bytes. proof: and the layout mounted.
 * Qualified: uid_valid, the unique ID was read twice alike; nonce, the adopted incarnation the
 * records held when proof was issued (zero: unadopted); blocked, the records block the part or
 * cannot be read, so its legacy layout was unmounted (protocol 13.4). */
static struct {
	bool identified;
	uint64_t proof;
	uint8_t jedec[3];
	od_imgstore_inspection_t inspected;
#if QUALIFIED
	bool uid_valid;
	uint8_t uid[16];
	uint8_t prefix[OD_IMGSTORE_PREFIX_SIZE];
	uint64_t nonce;
	bool blocked;
#endif
} s_module;

static struct {
	bool valid;
	bool identified;
	uint64_t proof;
	uint8_t jedec[3];
	od_imgstore_info_t geometry;
#if QUALIFIED
	bool uid_valid;
	uint8_t uid[16];
	uint8_t prefix[OD_IMGSTORE_PREFIX_SIZE];
	uint64_t nonce;
	struct od_board_carrier_nor pins; /* as the config declared them when proof was issued */
#endif
} s_carrier;

static uint8_t s_open_id = OD_STORE_ID_NONE;

#if QUALIFIED
/* Module wiring, as od_cmd_flash.c: for reset probes made before any mount. */
static const od_hal_spi_pins_t s_module_pins = { .mosi = 0x14u, .miso = 0x18u, .sck = 0x15u,
						 .cs = MODULE_CS };

/* The module's od_flash_nor singleton was deinitialized so that U5 could be driven. */
static bool s_module_parked;

static od_store_records_t s_records;

enum { LEASE_NONE = 0u, LEASE_WRITE, LEASE_ERASE, LEASE_ADOPT, LEASE_RESET, LEASE_INIT };

/* One qualified mutation at a time. lost: the lease is no longer usable; its proof has been
 * retired and nothing more is written under it. */
static struct {
	uint8_t kind;
	uint8_t id;
	uint8_t slot;
	bool opened;
	bool committed;
	bool lost;
	uint32_t crc;      /* upload: CRC-32 of the payload bytes programmed */
	uint64_t reserved; /* adoption, initialization: the proof the new incarnation gets */
} s_lease;

/* Each store's offer of owner-confirmed initialization, by ID - 1: the proof INFO issued for a
 * part holding no layout this config mounts, the state it was offered in, and the CRC of its
 * format sector as two agreeing reads gave it. The proof stands while later snapshots read the
 * same; zero: nothing offered. */
static struct {
	uint64_t proof;
	uint32_t sector_crc;
	uint8_t state;
} s_offer[2];

/* U5 driven through od_flash_nor on the open carrier session's pins. bound: device and context
 * are set up for the session open now. */
static od_flash_nor_device_t s_u5_dev;
static od_imgstore_ctx_t s_u5_ctx;
static bool s_u5_bound;
/* The rail power epoch the bound session was opened in: a session closed and reopened behind
 * the binding no longer holds the device and context set up for it. */
static uint32_t s_u5_epoch;

/* A reset probe's pinned selection: OD_STORE_ID_NONE, or the store probed last. */
static uint8_t s_reset_pinned = OD_STORE_ID_NONE;

#if OD_STORE_ORDERED_NAV
/* Each store's last full snapshot, for ordered navigation, which reads cached evidence only. It
 * stands while the proof it carries is the store's current one. */
static od_store_inventory_snapshot_t s_cached[2];
/* Stores a slideshow step may still snapshot in full, once (od_store_nordic_step_window()). */
static uint8_t s_prime;
#endif

/* The image a qualified display prepared, and how far the draw has streamed it. */
static struct {
	bool valid;
	uint8_t id;
	uint8_t slot;
	uint32_t len;
	uint32_t digest;
	uint32_t streamed; /* bytes handed to the panel, in order, and their CRC-32 */
	uint32_t crc;
} s_staged;

static void module_retire(void);
static void module_requalify(void);
static bool module_reprove(void);
static uint8_t u5_open(uint64_t proof);
static bool u5_close(void);
static bool u5_held(void);
static void qualify(od_store_inventory_snapshot_t *out, uint8_t id);
static bool module_blocked_by_records(void);
static uint8_t sector_stable(bool module, uint32_t *crc, bool *erased);
static void offer(od_store_inventory_snapshot_t *out, uint8_t id, const uint8_t uid[16],
		  bool stable, uint32_t crc, bool erased);
static uint8_t module_offer(od_store_inventory_snapshot_t *out);
#endif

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

#if QUALIFIED
static bool filled(const uint8_t *p, uint32_t n, uint8_t v)
{
	for (uint32_t i = 0u; i < n; i++) {
		if (p[i] != v) {
			return false;
		}
	}
	return true;
}

/* JEDEC bytes, then the unique ID twice (4Bh and four dummy bytes, P25Q16H section 10.41), on
 * the module bus the caller has open with the part awake. */
static bool module_read_ids(uint8_t jedec[3], uint8_t uid[16])
{
	static const uint8_t uid_cmd[5] = { 0x4Bu, 0u, 0u, 0u, 0u };
	const uint8_t jedec_cmd = 0x9Fu;
	uint8_t again[16];

	return od_hal_spi_xfer(&jedec_cmd, 1u, jedec, 3u) == OD_HAL_SPI_OK
	       && od_hal_spi_xfer(uid_cmd, sizeof uid_cmd, uid, 16u) == OD_HAL_SPI_OK
	       && od_hal_spi_xfer(uid_cmd, sizeof uid_cmd, again, sizeof again) == OD_HAL_SPI_OK
	       && memcmp(uid, again, sizeof again) == 0 && !filled(uid, 16u, 0x00u)
	       && !filled(uid, 16u, 0xFFu);
}
#endif

#if QUALIFIED
/* A config write keeps the carrier's proof and nonce while the layout inputs it was evaluated
 * against and the carrier pins the config declares are unchanged: the soldered part and its
 * layout are what they were. */
static bool carrier_unchanged(uint32_t identity_crc, uint32_t frame_bytes)
{
	const struct od_board_carrier_nor *nor = od_carrier_pins_declared(opendisplay_get_global_config());

	return s_carrier.valid && frame_bytes != 0u && identity_crc == s_identity_crc
	       && frame_bytes == s_frame_bytes && s_lease.kind == LEASE_NONE && nor != NULL
	       && memcmp(nor, &s_carrier.pins, sizeof *nor) == 0;
}
#endif

void od_store_nordic_reload(uint32_t identity_crc, uint32_t frame_bytes)
{
	s_identity_crc = identity_crc;
	s_frame_bytes = frame_bytes;
	memset(&s_module, 0, sizeof s_module);
	carrier_retire();
#if QUALIFIED
	if (s_lease.kind != LEASE_NONE) {
		s_lease.lost = true;
	}
	s_staged.valid = false;
	memset(s_offer, 0, sizeof s_offer);
#endif
	od_store_inventory_invalidate_bindings();
}

#if QUALIFIED
bool od_store_nordic_keep(uint32_t identity_crc, uint32_t frame_bytes)
{
	if (s_module.proof == 0u || s_module.blocked || !od_imgstore_status()->mounted
	    || frame_bytes == 0u || identity_crc != s_identity_crc || frame_bytes != s_frame_bytes
	    || s_lease.kind != LEASE_NONE || s_open_id != OD_STORE_ID_NONE || od_store_storing()) {
		return false;
	}
	if (!carrier_unchanged(identity_crc, frame_bytes)) {
		carrier_retire();
		s_offer[OD_STORE_NORDIC_CARRIER_ID - 1u].proof = 0u;
	}
	s_staged.valid = false;
	od_store_inventory_invalidate_bindings();
	return true;
}
#endif

bool od_store_nordic_mount(const od_hal_spi_pins_t *pins, uint32_t identity_crc,
			   uint32_t frame_bytes)
{
	const od_store_info_t *info = od_imgstore_status();
	od_flash_nor_info_t nor = { 0 };
	uint8_t prefix[OD_IMGSTORE_PREFIX_SIZE];
	od_imgstore_info_t geometry;
	od_imgstore_inspection_t inspected = OD_IMGSTORE_INSPECT_UNREADABLE;
	const bool mounted = od_imgstore_mount_existing(pins, identity_crc, frame_bytes, true);

#if QUALIFIED
	uint8_t ids[3];
	uint8_t uid[16];
	bool uid_valid = false;

	s_module_parked = false;
	memset(prefix, 0xFF, sizeof prefix);
#endif
	if (mounted) {
		nor = *od_flash_nor_info();
		inspected = OD_IMGSTORE_INSPECT_COMPATIBLE;
#if QUALIFIED
		uid_valid = od_flash_nor_read(0u, prefix, sizeof prefix) && module_read_ids(ids, uid);
#endif
	} else if (frame_bytes != 0u && od_flash_nor_init(pins, &nor)) {
		/* JEDEC and the prefix only; od_flash_nor_deinit() puts the part back to sleep. */
		if (od_flash_nor_read(0u, prefix, sizeof prefix)) {
			inspected = od_imgstore_decode_prefix(od_span_make(prefix, sizeof prefix),
							      nor.size_bytes, identity_crc, frame_bytes,
							      &geometry);
		}
#if QUALIFIED
		uid_valid = module_read_ids(ids, uid);
#endif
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
#if QUALIFIED
	s_module.uid_valid = uid_valid && ids[0] == nor.manufacturer && ids[1] == nor.mem_type
			     && ids[2] == nor.capacity_code;
	memcpy(s_module.uid, uid, sizeof uid);
	memcpy(s_module.prefix, prefix, sizeof prefix);
#endif
	if (mounted && info->capacity == nor.size_bytes) {
		s_module.proof = next_proof();
	}
	od_log_info("store %u: module %02X %02X %02X, %u bytes, layout %u",
		    (unsigned)OD_STORE_NORDIC_MODULE_ID, (unsigned)nor.manufacturer,
		    (unsigned)nor.mem_type, (unsigned)nor.capacity_code, (unsigned)nor.size_bytes,
		    (unsigned)inspected);
#if QUALIFIED
	if (mounted && module_blocked_by_records()) {
		/* The bus is still open from the mount; the unmount closes it. */
		od_log_warn("store %u: quarantined by the store records",
			    (unsigned)OD_STORE_NORDIC_MODULE_ID);
		od_imgstore_unmount();
		s_module.blocked = true;
		s_module.proof = 0u;
		return false;
	}
#endif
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
 * an erased prefix included, is too little evidence here: BLANK needs the whole format sector
 * read alike twice (offer(), in the qualified build). The part's verified capacity is reported
 * in every case. */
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

static uint8_t module_snapshot(od_store_inventory_snapshot_t *out)
{
	const od_store_info_t *info = od_imgstore_status();

	out->location = OD_STORE_LOCATION_MODULE;
	out->state = OD_STORE_STATE_UNKNOWN;
#if QUALIFIED
	if (s_module.blocked) {
		out->state = OD_STORE_STATE_QUARANTINED;
		out->region_bytes = MODULE_BYTES;
		out->erase_bytes = OD_NOR_SECTOR_SIZE;
		return 0u;
	}
	if (s_module.proof == 0u && s_module.identified && info->mounted && s_lease.kind == LEASE_NONE
	    && s_open_id == OD_STORE_ID_NONE && !od_store_storing()) {
		module_requalify();
	}
#endif
	if (s_module.proof != 0u) {
		/* A mounted layout that has since been unmounted proves nothing now. */
		if (info->mounted) {
			readable(out, s_module.proof, info, MODULE_BYTES);
#if QUALIFIED
			qualify(out, OD_STORE_NORDIC_MODULE_ID);
#endif
		}
	} else if (s_module.identified) {
		unreadable(out, s_module.inspected, MODULE_BYTES);
#if QUALIFIED
		return module_offer(out);
#endif
	}
	return 0u;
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
#if QUALIFIED
		qualify(out, OD_STORE_NORDIC_CARRIER_ID);
#endif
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
#if QUALIFIED
	inspected = od_imgstore_decode_prefix(od_span_make(prefix, sizeof prefix), CARRIER_BYTES,
					      s_identity_crc, s_frame_bytes, &geometry);
	uint8_t uid[16];
	const bool uid_valid = read && od_carrier_nor_unique_id(uid);
	uint32_t sector_crc = 0u;
	bool erased = false;
	/* The format sector only for a part this config does not mount: initialization evidence. */
	const bool stable = read && uid_valid && inspected != OD_IMGSTORE_INSPECT_COMPATIBLE
			    && sector_stable(false, &sector_crc, &erased) == 0u;
#endif
	if (!od_carrier_nor_close() || !read) {
		return 0u;
	}
#if !QUALIFIED
	inspected = od_imgstore_decode_prefix(od_span_make(prefix, sizeof prefix), CARRIER_BYTES,
					      s_identity_crc, s_frame_bytes, &geometry);
#endif
	memcpy(s_carrier.jedec, jedec, sizeof jedec);
	if (inspected != OD_IMGSTORE_INSPECT_COMPATIBLE) {
		s_carrier.identified = true;
		unreadable(out, inspected, CARRIER_BYTES);
#if QUALIFIED
		if (uid_valid) {
			s_carrier.uid_valid = true;
			memcpy(s_carrier.uid, uid, sizeof uid);
		}
		memcpy(s_carrier.prefix, prefix, sizeof prefix);
		s_carrier.pins = *nor;
		offer(out, OD_STORE_NORDIC_CARRIER_ID, uid, stable, sector_crc, erased);
#endif
		return 0u;
	}
	s_carrier.valid = true;
	s_carrier.proof = next_proof();
	s_carrier.geometry = geometry;
#if QUALIFIED
	memcpy(s_carrier.prefix, prefix, sizeof prefix);
	s_carrier.uid_valid = uid_valid;
	memcpy(s_carrier.uid, uid, sizeof uid);
	s_carrier.pins = *nor;
#endif
	od_log_info("store %u: carrier %02X %02X %02X, %u slots", (unsigned)OD_STORE_NORDIC_CARRIER_ID,
		    (unsigned)jedec[0], (unsigned)jedec[1], (unsigned)jedec[2],
		    (unsigned)geometry.slot_count);
	readable(out, s_carrier.proof, &geometry, CARRIER_BYTES);
#if QUALIFIED
	qualify(out, OD_STORE_NORDIC_CARRIER_ID);
#endif
	return 0u;
}

uint8_t od_store_inventory_app_snapshot(const od_store_binding_t *binding,
					od_store_inventory_snapshot_t *out)
{
	memset(out, 0, sizeof *out);
	if (binding->id == OD_STORE_NORDIC_MODULE_ID) {
		const uint8_t err = module_snapshot(out);

#if QUALIFIED && OD_STORE_ORDERED_NAV
		if (err == 0u) {
			s_cached[0] = *out;
		}
#endif
		return err;
	}
	if (binding->id == OD_STORE_NORDIC_CARRIER_ID) {
#if QUALIFIED && OD_STORE_ORDERED_NAV
		const uint8_t err = carrier_snapshot(out);

		if (err == 0u) {
			s_cached[1] = *out;
		}
		return err;
#else
		return carrier_snapshot(out);
#endif
	}
	return OD_ERR_STORE_UNKNOWN_STORE;
}

#if QUALIFIED && OD_STORE_ORDERED_NAV
/* The proof a store holds now, without reading it: zero once retired or unmounted. */
static uint64_t current_proof(uint8_t id)
{
	if (id == OD_STORE_NORDIC_MODULE_ID) {
		return od_imgstore_status()->mounted && !s_module.blocked ? s_module.proof : 0u;
	}
	return s_carrier.valid ? s_carrier.proof : 0u;
}

void od_store_nordic_step_window(bool open)
{
	s_prime = open ? 3u : 0u;
}

uint8_t od_store_inventory_app_cached_snapshot(const od_store_binding_t *binding,
					       od_store_inventory_snapshot_t *out)
{
	const uint8_t id = binding->id;
	uint8_t bit;

	if (id != OD_STORE_NORDIC_MODULE_ID && id != OD_STORE_NORDIC_CARRIER_ID) {
		return OD_ERR_STORE_UNKNOWN_STORE;
	}
	bit = (uint8_t)(1u << (id - 1u));
	/* Inside a slideshow step, a store with no current evidence gets one full snapshot: the
	 * module after mount, U5 (a rail cycle) after boot or a lost proof. A failure leaves it
	 * unavailable, so the step skips it. */
	if ((s_prime & bit) != 0u) {
		s_prime &= (uint8_t)~bit;
		if (s_cached[id - 1u].proof == 0u || s_cached[id - 1u].proof != current_proof(id)) {
			(void)od_store_inventory_app_snapshot(binding, out);
		}
	}
	*out = s_cached[id - 1u];
	if (out->proof == 0u || out->proof != current_proof(id)) {
		memset(out, 0, sizeof *out);
		out->location = id == OD_STORE_NORDIC_MODULE_ID ? OD_STORE_LOCATION_MODULE
							      : OD_STORE_LOCATION_CARRIER;
		out->state = OD_STORE_STATE_UNKNOWN;
	}
	return 0u;
}

uint64_t od_slideshow_app_incarnation(const od_store_binding_t *binding, uint64_t proof)
{
	if (proof == 0u || proof != current_proof(binding->id)) {
		return 0u;
	}
	return binding->id == OD_STORE_NORDIC_MODULE_ID ? s_module.nonce : s_carrier.nonce;
}
#endif

uint8_t od_store_inventory_app_open(const od_store_binding_t *binding, uint64_t proof)
{
	if (s_open_id != OD_STORE_ID_NONE) {
		return OD_ERR_STORE_BUSY;
	}
#if QUALIFIED
	if (s_lease.kind != LEASE_NONE) {
		return OD_ERR_STORE_BUSY;
	}
#endif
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
#if QUALIFIED
	/* Reads go through the same bound session as writes, so a display reads what was written. */
	const uint8_t err = u5_open(proof);
	if (err == 0u) {
		s_open_id = OD_STORE_NORDIC_CARRIER_ID;
	}
	return err;
#endif
	/* The part was identified when the snapshot issued the proof and is not identified again.
	 * A failed open retires the proof; the next INFO re-reads the part under a new one. */
	if (od_carrier_nor_open() != OD_CARRIER_NOR_OK) {
		carrier_retire();
		return OD_ERR_STORE_STALE;
	}
	s_open_id = OD_STORE_NORDIC_CARRIER_ID;
	return 0u;
}

bool od_store_inventory_app_slot(uint8_t index, od_store_slot_t *out)
{
	uint8_t header[OD_IMGSTORE_SLOT_HEADER_SIZE];
	uint8_t id = s_open_id;

#if QUALIFIED
	/* A write or erase lease reads its own store. */
	if (id == OD_STORE_ID_NONE && (s_lease.kind == LEASE_WRITE || s_lease.kind == LEASE_ERASE)) {
		if (s_lease.lost) {
			return false;
		}
		id = s_lease.id;
	}
	if (id == OD_STORE_NORDIC_CARRIER_ID) {
		return s_u5_bound && od_imgstore_ctx_slot(&s_u5_ctx, index, out);
	}
#endif
	if (id == OD_STORE_NORDIC_MODULE_ID) {
		return od_store_slot(index, out);
	}
	if (id != OD_STORE_NORDIC_CARRIER_ID || index >= s_carrier.geometry.slot_count) {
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
#if QUALIFIED
	s_staged.valid = false;
	if (id == OD_STORE_NORDIC_CARRIER_ID) {
		if (!u5_close()) {
			carrier_retire();
			return OD_ERR_STORE_IO;
		}
		return 0u;
	}
#endif
	if (id == OD_STORE_NORDIC_MODULE_ID) {
		od_flash_store_sleep();
	} else if (id == OD_STORE_NORDIC_CARRIER_ID && !od_carrier_nor_close()) {
		/* Recovery holds the rail; the next INFO re-reads the part under a new proof. */
		carrier_retire();
		return OD_ERR_STORE_IO;
	}
	return 0u;
}

#if QUALIFIED
/* ---- evidence ---------------------------------------------------------------------------- */

static void evidence(od_store_evidence_t *ev, uint8_t id, const uint8_t uid[16], uint32_t bytes,
		     const uint8_t prefix[OD_IMGSTORE_PREFIX_SIZE], bool compatible)
{
	memset(ev, 0, sizeof *ev);
	ev->capacity = bytes;
	ev->start = 0u;
	ev->length = bytes;
	ev->layout = od_imgstore_crc32(0u, prefix, OD_IMGSTORE_PREFIX_SIZE);
	memcpy(ev->identity, uid, sizeof ev->identity);
	ev->id = id;
	ev->backend = OD_STORE_BACKEND_RAW;
	ev->proven = true;
	ev->compatible = compatible;
}

static bool module_evidence(od_store_evidence_t *ev)
{
	if (!s_module.uid_valid || s_module.proof == 0u) {
		return false;
	}
	evidence(ev, OD_STORE_NORDIC_MODULE_ID, s_module.uid, MODULE_BYTES, s_module.prefix, true);
	return true;
}

static bool carrier_evidence(od_store_evidence_t *ev)
{
	if (!s_carrier.valid || !s_carrier.uid_valid) {
		return false;
	}
	evidence(ev, OD_STORE_NORDIC_CARRIER_ID, s_carrier.uid, CARRIER_BYTES, s_carrier.prefix, true);
	return true;
}

static void module_retire(void)
{
	s_module.proof = 0u;
	s_module.nonce = 0u;
	if (s_lease.kind != LEASE_NONE && s_lease.id == OD_STORE_NORDIC_MODULE_ID) {
		s_lease.lost = true;
	}
}

static void carrier_lost(void)
{
	carrier_retire();
	if (s_lease.kind != LEASE_NONE && s_lease.id == OD_STORE_NORDIC_CARRIER_ID) {
		s_lease.lost = true;
	}
}

/* ---- the module singleton, parked while U5 is driven -------------------------------------- */

static bool module_park(void)
{
	if (s_module_parked || !od_flash_nor_info()->present) {
		return true;
	}
	if (od_flash_store_awake() || od_store_storing()) {
		return false;
	}
	od_flash_nor_deinit();
	s_module_parked = true;
	return true;
}

bool od_store_nordic_module_parked(void)
{
	return s_module_parked;
}

bool od_store_nordic_module_unpark(void)
{
	od_flash_nor_info_t nor;

	if (!s_module_parked) {
		return false;
	}
	s_module_parked = false;
	if (!od_flash_nor_init(&s_module_pins, &nor)) {
		od_log_warn("store %u: module did not come back from parking",
			    (unsigned)OD_STORE_NORDIC_MODULE_ID);
		od_flash_nor_deinit();
		module_retire();
		s_module.identified = false;
		return false;
	}
	return true;
}

/* Reads only, with the module awake on return (the caller sleeps it): the same JEDEC bytes,
 * unique ID and layout prefix as the proof was issued for, and the layout still mounted. */
static bool module_reprove(void)
{
	uint8_t jedec[3];
	uint8_t uid[16];
	uint8_t prefix[OD_IMGSTORE_PREFIX_SIZE];

	od_flash_store_wake();
	if (!od_flash_store_awake() || !od_imgstore_status()->mounted || !module_read_ids(jedec, uid)
	    || memcmp(jedec, s_module.jedec, sizeof jedec) != 0
	    || memcmp(uid, s_module.uid, sizeof uid) != 0
	    || !od_flash_nor_read(0u, prefix, sizeof prefix)
	    || memcmp(prefix, s_module.prefix, sizeof prefix) != 0) {
		module_retire();
		return false;
	}
	return true;
}

static void module_requalify(void)
{
	od_imgstore_info_t geometry;
	uint8_t jedec[3];
	uint8_t uid[16];
	uint8_t prefix[OD_IMGSTORE_PREFIX_SIZE];
	bool ok;

	od_flash_store_wake();
	ok = od_flash_store_awake() && module_read_ids(jedec, uid)
	     && memcmp(jedec, s_module.jedec, sizeof jedec) == 0
	     && od_flash_nor_read(0u, prefix, sizeof prefix)
	     && od_imgstore_decode_prefix(od_span_make(prefix, sizeof prefix), MODULE_BYTES,
					  s_identity_crc, s_frame_bytes, &geometry)
			== OD_IMGSTORE_INSPECT_COMPATIBLE;
	od_flash_store_sleep();
	if (ok) {
		s_module.uid_valid = true;
		memcpy(s_module.uid, uid, sizeof uid);
		memcpy(s_module.prefix, prefix, sizeof prefix);
		s_module.nonce = 0u;
		s_module.proof = next_proof();
	}
}

/* ---- media reads and erases ---------------------------------------------------------------- */

typedef enum { RANGE_ERASED = 0, RANGE_DIRTY, RANGE_IO } range_t;

/* Whether every byte of the range reads erased, on the module bus or the bound U5 device. */
static range_t range_state(bool module, uint32_t addr, uint32_t len)
{
	static uint8_t buf[256];

	for (uint32_t off = 0u; off < len; off += sizeof buf) {
		const uint32_t n = len - off < sizeof buf ? len - off : (uint32_t)sizeof buf;
		bool read;

		if ((off & (OD_NOR_SECTOR_SIZE - 1u)) == 0u) {
			od_watchdog_app_service();
		}
		read = module ? od_flash_nor_read(addr + off, buf, n)
			      : od_imgstore_ctx_app_device(ROUTE_CARRIER) != NULL
				&& od_flash_nor_device_read(&s_u5_dev, addr + off,
							    od_mut_span_make(buf, n));
		if (!read) {
			return RANGE_IO;
		}
		if (!filled(buf, n, 0xFFu)) {
			return RANGE_DIRTY;
		}
	}
	return RANGE_ERASED;
}

static bool erase_sector(bool module, uint32_t addr)
{
	if (module) {
		return od_flash_nor_erase_sector_sync(addr, OD_CARRIER_NOR_BUSY_TIMEOUT_MS);
	}
	return od_imgstore_ctx_app_device(ROUTE_CARRIER) != NULL
	       && od_flash_nor_device_erase_sector_sync(&s_u5_dev, addr,
							OD_CARRIER_NOR_BUSY_TIMEOUT_MS);
}

/* ---- quarantine (protocol 13.4) ------------------------------------------------------------ */

/* Records that block the mounted module, or that cannot be read, block it for legacy image
 * access and playback as well as qualified access. Without a proven unique ID the module is
 * checked as unproven evidence, which any active raw entry blocks. */
static bool module_blocked_by_records(void)
{
	od_store_evidence_t ev;

	if (!module_evidence(&ev)) {
		memset(&ev, 0, sizeof ev);
		ev.id = OD_STORE_NORDIC_MODULE_ID;
		ev.backend = OD_STORE_BACKEND_RAW;
	}
	return od_store_records_load(&s_records) != OD_STORE_RECORD_OK
	       || od_store_records_lookup(&s_records, &ev, NULL) == OD_STORE_RECORD_BLOCKED;
}

/* Unmount the module's legacy layout while the records block it, so every legacy path (upload,
 * erase, slot list, playback, slideshow) finds no store. Not while the layout is in use: the
 * next check catches it. The block lasts until the next mount re-reads the records. */
static void module_quarantine(void)
{
	if (s_module.blocked || !od_imgstore_status()->mounted || od_store_storing()
	    || s_open_id != OD_STORE_ID_NONE || s_lease.kind != LEASE_NONE
	    || !module_blocked_by_records()) {
		return;
	}
	od_log_warn("store %u: quarantined by the store records", (unsigned)OD_STORE_NORDIC_MODULE_ID);
	od_flash_store_unmount();
	module_retire();
	s_module.blocked = true;
}

/* ---- U5 sessions ------------------------------------------------------------------------- */

/* Reads nothing: the bound session is the one proven, still in its power epoch. */
static bool u5_held(void)
{
	return s_u5_bound && s_u5_epoch == od_rail_power_epoch() && od_carrier_nor_lend();
}

const od_flash_nor_device_t *od_imgstore_ctx_app_device(uint8_t route)
{
	/* Checked before every U5 transaction od_imgstore makes: the session still holds the part
	 * it restored, and the module cannot be selected. */
	if (route != ROUTE_CARRIER || !u5_held() || !module_park()) {
		return NULL;
	}
	return &s_u5_dev;
}

/* Reads only: the same JEDEC bytes, unique ID and layout prefix, in the bound session. */
static bool u5_reprove(void)
{
	uint8_t jedec[3];
	uint8_t prefix[OD_IMGSTORE_PREFIX_SIZE];
	uint8_t uid[16];

	if (!u5_held() || !carrier_read_evidence(jedec, prefix) || !od_carrier_nor_unique_id(uid)
	    || memcmp(jedec, s_carrier.jedec, sizeof jedec) != 0
	    || memcmp(prefix, s_carrier.prefix, sizeof prefix) != 0
	    || memcmp(uid, s_carrier.uid, sizeof uid) != 0) {
		carrier_lost();
		return false;
	}
	return true;
}

static bool u5_close(void)
{
	if (s_u5_bound) {
		od_imgstore_ctx_abort(&s_u5_ctx);
		(void)od_imgstore_ctx_unmount(&s_u5_ctx);
		/* The rail drops at close: no deinit, which would send B9 through od_hal_spi. */
		memset(&s_u5_dev, 0, sizeof s_u5_dev);
		s_u5_bound = false;
	}
	return od_carrier_nor_close();
}

/* Open the carrier session and bind the device, with no layout mounted. Zero, or with the
 * session closed: BUSY, STALE (a faulted session) or IO (the session or device failed). */
static uint8_t u5_session(void)
{
	const struct od_board_carrier_nor *nor = od_carrier_pins_declared(opendisplay_get_global_config());
	od_hal_spi_pins_t pins;

	if (nor == NULL) {
		return OD_ERR_STORE_STALE;
	}
	if (!module_park()) {
		return OD_ERR_STORE_BUSY;
	}
	switch (od_carrier_nor_state()) {
	case OD_CARRIER_NOR_CLOSED:
		break;
	case OD_CARRIER_NOR_FAULTED:
		carrier_lost();
		return OD_ERR_STORE_STALE;
	default:
		return OD_ERR_STORE_BUSY;
	}
	/* A failed open releases the rail itself, or holds it in recovery (later opens are BUSY). */
	if (od_carrier_nor_open() != OD_CARRIER_NOR_OK) {
		return OD_ERR_STORE_IO;
	}
	s_u5_bound = true;
	s_u5_epoch = od_rail_power_epoch();
	pins = (od_hal_spi_pins_t){ .mosi = nor->mosi, .miso = nor->miso, .sck = nor->sck,
				    .cs = nor->cs };
	memset(&s_u5_dev, 0, sizeof s_u5_dev);
	if (!u5_held() || !od_flash_nor_device_init(&s_u5_dev, &pins)) {
		/* A close that cannot confirm idle leaves recovery holding the rail; a fault it
		 * latches is STALE at the next open. */
		(void)u5_close();
		return OD_ERR_STORE_IO;
	}
	return 0u;
}

/* Open the carrier session for the proof and bind the device and context. The part was
 * identified when the store was adopted and is not identified again here. Zero, or with the
 * session closed: BUSY, STALE (the proof retired: a proof mismatch or a faulted session) or IO
 * (the session, device or context failed; the proof stands and a retry may succeed). */
static uint8_t u5_open(uint64_t proof)
{
	uint8_t err;

	if (!s_carrier.valid || !s_carrier.uid_valid || proof == 0u || proof != s_carrier.proof) {
		return OD_ERR_STORE_STALE;
	}
	err = u5_session();
	if (err != 0u) {
		return err;
	}
	if (!od_imgstore_ctx_mount(&s_u5_ctx, ROUTE_CARRIER, s_identity_crc, s_frame_bytes, true)) {
		(void)u5_close();
		return OD_ERR_STORE_IO;
	}
	return 0u;
}

/* ---- inventory refinement ---------------------------------------------------------------- */

/* The records' view of a readable store: adoption, quarantine, and the proof and nonce that go
 * with them. A changed incarnation gets a fresh proof, so a reference to the old one is STALE. */
static void qualify(od_store_inventory_snapshot_t *out, uint8_t id)
{
	const bool module = id == OD_STORE_NORDIC_MODULE_ID;
	uint64_t *proof = module ? &s_module.proof : &s_carrier.proof;
	uint64_t *held = module ? &s_module.nonce : &s_carrier.nonce;
	od_store_evidence_t ev;
	uint64_t nonce = 0u;
	od_store_record_access_t access = OD_STORE_RECORD_BLOCKED;

	if (out->state != OD_STORE_STATE_READ_ONLY) {
		return;
	}
	/* Unproven evidence still meets the records: any active raw entry blocks it. */
	const bool proven = module ? module_evidence(&ev) : carrier_evidence(&ev);
	if (!proven) {
		memset(&ev, 0, sizeof ev);
		ev.id = id;
		ev.backend = OD_STORE_BACKEND_RAW;
	}
	if (od_store_records_load(&s_records) == OD_STORE_RECORD_OK) {
		access = od_store_records_lookup(&s_records, &ev, &nonce);
	}
	if (!proven && access == OD_STORE_RECORD_UNADOPTED) {
		return;
	}
	switch (access) {
	case OD_STORE_RECORD_ADOPTED:
		if (nonce != *held) {
			*held = nonce;
			*proof = next_proof();
		}
		out->proof = *proof;
		out->state = OD_STORE_STATE_AVAILABLE;
		out->flags |= OD_STORE_FLAG_ADOPTED | OD_STORE_FLAG_WRITE_DIRECT |
			      OD_STORE_FLAG_WRITE_PIPE | OD_STORE_FLAG_DISPLAY | OD_STORE_FLAG_ERASE |
			      OD_STORE_FLAG_ERASE_ALL;
		break;
	case OD_STORE_RECORD_UNADOPTED:
		if (*held != 0u) {
			*held = 0u;
			*proof = next_proof();
		}
		out->proof = *proof;
		if (od_store_records_adopt_check(&s_records, &ev) == OD_STORE_RECORD_OK) {
			out->flags |= OD_STORE_FLAG_ADOPT;
		}
		break;
	default:
		out->state = OD_STORE_STATE_QUARANTINED;
		out->flags = 0u;
		if (module) {
			module_quarantine();
		}
		break;
	}
}

/* ---- leases ------------------------------------------------------------------------------ */

static bool lease_free(void)
{
	return s_lease.kind == LEASE_NONE && s_open_id == OD_STORE_ID_NONE && !od_store_storing()
	       && !s_u5_bound;
}

/* Take the store for a qualified mutation: reads only, the module left awake or the U5 session
 * bound. Zero, BUSY, STALE (proof retired), IO or UNKNOWN_STORE. */
static uint8_t lease_take(uint8_t kind, const od_store_binding_t *binding, uint64_t proof,
			  od_store_evidence_t *ev, uint64_t *nonce)
{
	uint8_t err;

	if (!lease_free()) {
		return OD_ERR_STORE_BUSY;
	}
	if (binding->id == OD_STORE_NORDIC_MODULE_ID) {
		if (proof == 0u || proof != s_module.proof || !od_imgstore_status()->mounted
		    || !s_module.uid_valid) {
			return OD_ERR_STORE_STALE;
		}
		od_flash_store_wake();
		if (!od_flash_store_awake()) {
			od_flash_store_sleep();
			return OD_ERR_STORE_IO;
		}
		(void)module_evidence(ev);
		*nonce = s_module.nonce;
	} else if (binding->id == OD_STORE_NORDIC_CARRIER_ID) {
		err = u5_open(proof);
		if (err != 0u) {
			return err;
		}
		(void)carrier_evidence(ev);
		*nonce = s_carrier.nonce;
	} else {
		return OD_ERR_STORE_UNKNOWN_STORE;
	}
	memset(&s_lease, 0, sizeof s_lease);
	s_lease.kind = kind;
	s_lease.id = binding->id;
	return 0u;
}

/* Release the store. False when the U5 session could not be closed (recovery holds the rail). */
static bool lease_drop(void)
{
	const uint8_t id = s_lease.id;
	bool closed = true;

	if (id == OD_STORE_NORDIC_MODULE_ID) {
		od_flash_store_sleep();
	} else if (id == OD_STORE_NORDIC_CARRIER_ID) {
		closed = u5_close();
		if (!closed) {
			carrier_lost();
		}
	}
	memset(&s_lease, 0, sizeof s_lease);
	return closed;
}

/* Re-prove the leased store with reads, before adoption writes the store records. */
static bool lease_reprove(void)
{
	if (s_lease.lost) {
		return false;
	}
	if (!(s_lease.id == OD_STORE_NORDIC_MODULE_ID ? module_reprove() : u5_reprove())) {
		s_lease.lost = true;
	}
	return !s_lease.lost;
}

/* Reads nothing: the parts are soldered, so the store identified at mount or snapshot, under
 * whose proof the lease was taken, stays the leased store until the proof is retired. A failed
 * flash operation is an I/O error, not a medium change. */
static bool lease_current(void)
{
	return !s_lease.lost;
}

static void retire_leased(void)
{
	if (s_lease.id == OD_STORE_NORDIC_MODULE_ID) {
		module_retire();
	} else {
		carrier_lost();
	}
}

/* ---- adoption ---------------------------------------------------------------------------- */

uint8_t od_store_adopt_app_open(const od_store_binding_t *binding, uint64_t proof,
				od_store_adopt_lease_t *out)
{
	uint64_t nonce = 0u;
	const uint8_t err = lease_take(LEASE_ADOPT, binding, proof, &out->evidence, &nonce);

	if (err != 0u) {
		return err;
	}
	s_lease.reserved = next_proof();
	out->records = &s_records;
	out->next_proof = s_lease.reserved;
	return 0u;
}

uint8_t od_store_adopt_app_recheck(const od_store_binding_t *binding, uint64_t proof)
{
	const uint64_t held = binding->id == OD_STORE_NORDIC_MODULE_ID ? s_module.proof
								       : s_carrier.proof;

	if (s_lease.kind != LEASE_ADOPT || s_lease.id != binding->id || proof != held) {
		return OD_ERR_STORE_STALE;
	}
	return lease_reprove() ? 0u : OD_ERR_STORE_STALE;
}

void od_store_adopt_app_finish(const od_store_binding_t *binding, uint64_t nonce, bool invalidate)
{
	const uint64_t reserved = s_lease.reserved;
	const bool lost = s_lease.lost;

	if (s_lease.kind != LEASE_ADOPT || s_lease.id != binding->id) {
		return;
	}
	(void)lease_drop();
	if (nonce != 0u && !lost) {
		if (binding->id == OD_STORE_NORDIC_MODULE_ID) {
			s_module.proof = reserved;
			s_module.nonce = nonce;
		} else if (s_carrier.valid) {
			s_carrier.proof = reserved;
			s_carrier.nonce = nonce;
		}
	} else if (invalidate || nonce != 0u) {
		if (binding->id == OD_STORE_NORDIC_MODULE_ID) {
			module_retire();
		} else {
			carrier_lost();
		}
	}
}

/* ---- initialization (protocol 13.2) ------------------------------------------------------- */

/* Part reads for initialization evidence: the module singleton, the bound U5 device, or the
 * carrier session an inventory snapshot holds open. */
static bool part_read(bool module, uint32_t addr, uint8_t *buf, uint32_t n)
{
	const od_flash_nor_device_t *dev;

	if (module) {
		return od_flash_nor_read(addr, buf, n);
	}
	if (!s_u5_bound) {
		return od_carrier_nor_read(addr, buf, n);
	}
	dev = od_imgstore_ctx_app_device(ROUTE_CARRIER);
	return dev != NULL && od_flash_nor_device_read(dev, addr, od_mut_span_make(buf, n));
}

/* Two independent reads of the whole format sector (protocol 12.3). Zero with the CRC of the
 * sector when both agree, erased when both read every byte FF; IO when a read failed; STALE
 * when the reads differ. */
static uint8_t sector_stable(bool module, uint32_t *crc, bool *erased)
{
	uint8_t buf[64];
	uint32_t pass_crc[2] = { 0u, 0u };

	*erased = true;
	for (unsigned pass = 0u; pass < 2u; pass++) {
		od_watchdog_app_service();
		for (uint32_t off = 0u; off < OD_NOR_SECTOR_SIZE; off += sizeof buf) {
			if (!part_read(module, off, buf, sizeof buf)) {
				*erased = false;
				return OD_ERR_STORE_IO;
			}
			pass_crc[pass] = od_imgstore_crc32(pass_crc[pass], buf, sizeof buf);
			*erased = *erased && filled(buf, sizeof buf, 0xFFu);
		}
	}
	*crc = pass_crc[0];
	return pass_crc[0] == pass_crc[1] ? 0u : OD_ERR_STORE_STALE;
}

/* Under the initialization lease: the format sector reads, twice alike, as it did when the
 * offer's proof was issued. A failed read is IO and keeps the proof while the part is still held
 * (the parts are soldered; U5 in the session's power epoch). Any difference, or a read failure
 * with U5 no longer held, retires the offer: STALE. */
static uint8_t sector_reprove(uint8_t id)
{
	const bool module = id == OD_STORE_NORDIC_MODULE_ID;
	uint32_t crc = 0u;
	bool erased;
	const uint8_t err = sector_stable(module, &crc, &erased);

	if (err == OD_ERR_STORE_IO && (module || u5_held())) {
		return OD_ERR_STORE_IO;
	}
	if (err == 0u && crc == s_offer[id - 1u].sector_crc) {
		return 0u;
	}
	s_offer[id - 1u].proof = 0u;
	s_lease.lost = true;
	return OD_ERR_STORE_STALE;
}

/* The layout initialization publishes for this config on the part. */
static bool intended_layout(uint8_t id, uint8_t prefix[OD_IMGSTORE_PREFIX_SIZE],
			    od_imgstore_info_t *geometry)
{
	return s_frame_bytes != 0u
	       && od_imgstore_encode_prefix(id == OD_STORE_NORDIC_MODULE_ID ? MODULE_BYTES
									  : CARRIER_BYTES,
					    s_identity_crc, s_frame_bytes, prefix, geometry);
}

/* After unreadable(): a format sector read alike twice and erased throughout is BLANK (protocol
 * 12.3 rule 1). A BLANK, FOREIGN or INCOMPATIBLE part with a unique ID, a layout this config can
 * format and store records that admit it is offered INITIALIZE under a proof of its own. Records
 * that cannot be loaded, or that block the location (a reset pending included), make it
 * QUARANTINED instead. */
static void offer(od_store_inventory_snapshot_t *out, uint8_t id, const uint8_t uid[16],
		  bool stable, uint32_t crc, bool erased)
{
	uint8_t prefix[OD_IMGSTORE_PREFIX_SIZE];
	od_imgstore_info_t geometry;
	od_store_evidence_t ev;
	uint32_t retire_bytes;
	uint32_t commit_bytes;
	od_store_record_result_t check = OD_STORE_RECORD_UNPROVEN;

	if (stable && erased && out->state == OD_STORE_STATE_UNKNOWN) {
		out->state = OD_STORE_STATE_BLANK;
	}
	if (stable
	    && (out->state == OD_STORE_STATE_BLANK || out->state == OD_STORE_STATE_FOREIGN
		|| out->state == OD_STORE_STATE_INCOMPATIBLE)
	    && intended_layout(id, prefix, &geometry)) {
		evidence(&ev, id, uid, id == OD_STORE_NORDIC_MODULE_ID ? MODULE_BYTES : CARRIER_BYTES,
			 prefix, true);
		check = od_store_records_load(&s_records);
		if (check == OD_STORE_RECORD_OK) {
			check = od_store_records_initialize_check(&s_records, &ev, &retire_bytes,
								  &commit_bytes);
		}
	}
	if (check != OD_STORE_RECORD_OK && check != OD_STORE_RECORD_CAPACITY) {
		s_offer[id - 1u].proof = 0u;
		/* Records unloadable, BLOCKED or mid-reset: QUARANTINED, never an offer. */
		if (check != OD_STORE_RECORD_UNPROVEN) {
			out->state = OD_STORE_STATE_QUARANTINED;
		}
		return;
	}
	if (s_offer[id - 1u].proof == 0u || s_offer[id - 1u].sector_crc != crc
	    || s_offer[id - 1u].state != out->state) {
		s_offer[id - 1u].proof = next_proof();
		s_offer[id - 1u].sector_crc = crc;
		s_offer[id - 1u].state = out->state;
	}
	out->proof = s_offer[id - 1u].proof;
	out->flags = OD_STORE_FLAG_INITIALIZE;
}

/* An identified module with no mounted layout: read its format sector with the singleton, when
 * nothing else holds the bus. */
static uint8_t module_offer(od_store_inventory_snapshot_t *out)
{
	od_flash_nor_info_t nor;
	uint8_t prefix[OD_IMGSTORE_PREFIX_SIZE];
	od_imgstore_info_t geometry;
	uint32_t crc = 0u;
	bool erased = false;
	bool stable = false;

	if (!s_module.uid_valid || s_frame_bytes == 0u || od_imgstore_status()->mounted) {
		s_offer[0].proof = 0u;
		return 0u;
	}
	/* Contention bars a coherent read; the offer stands. */
	if (s_lease.kind != LEASE_NONE || s_open_id != OD_STORE_ID_NONE || s_u5_bound
	    || od_flash_store_awake() || od_flash_nor_info()->present
	    || od_carrier_nor_state() != OD_CARRIER_NOR_CLOSED) {
		return OD_ERR_STORE_BUSY;
	}
	if (od_flash_nor_init(&s_module_pins, &nor) && nor.size_bytes == MODULE_BYTES
	    && nor.manufacturer == s_module.jedec[0] && nor.mem_type == s_module.jedec[1]
	    && nor.capacity_code == s_module.jedec[2] && od_flash_nor_read(0u, prefix, sizeof prefix)) {
		/* The prefix as it is now: an interrupted initialization may have changed it. */
		s_module.inspected = od_imgstore_decode_prefix(od_span_make(prefix, sizeof prefix),
							       MODULE_BYTES, s_identity_crc,
							       s_frame_bytes, &geometry);
		memcpy(s_module.prefix, prefix, sizeof prefix);
		unreadable(out, s_module.inspected, MODULE_BYTES);
		stable = sector_stable(true, &crc, &erased) == 0u;
	}
	od_flash_nor_deinit();
	offer(out, OD_STORE_NORDIC_MODULE_ID, s_module.uid, stable, crc, erased);
	return 0u;
}

/* Release an initialization lease: the module singleton unless the new layout is mounted on
 * it, or the U5 session. False when the U5 session could not be closed. */
static bool init_drop(void)
{
	bool closed = true;

	if (s_lease.id == OD_STORE_NORDIC_MODULE_ID) {
		if (!od_imgstore_status()->mounted) {
			od_flash_nor_deinit();
		}
	} else if (!u5_close()) {
		closed = false;
		carrier_lost();
		s_offer[OD_STORE_NORDIC_CARRIER_ID - 1u].proof = 0u;
	}
	memset(&s_lease, 0, sizeof s_lease);
	return closed;
}

uint8_t od_store_initialize_app_open(const od_store_binding_t *binding, uint64_t proof,
				     od_store_initialize_lease_t *out)
{
	const uint8_t id = binding->id;
	const bool module = id == OD_STORE_NORDIC_MODULE_ID;
	uint8_t prefix[OD_IMGSTORE_PREFIX_SIZE];
	od_imgstore_info_t geometry;
	od_flash_nor_info_t nor;
	uint8_t err;

	if (!module && id != OD_STORE_NORDIC_CARRIER_ID) {
		return OD_ERR_STORE_UNKNOWN_STORE;
	}
	if (!lease_free() || (module && od_flash_store_awake())) {
		return OD_ERR_STORE_BUSY;
	}
	if (proof == 0u || proof != s_offer[id - 1u].proof || !intended_layout(id, prefix, &geometry)
	    || (module ? !s_module.uid_valid || od_imgstore_status()->mounted
		       : !s_carrier.uid_valid || s_carrier.valid)) {
		return OD_ERR_STORE_STALE;
	}
	if (module) {
		if (!od_flash_nor_init(&s_module_pins, &nor) || nor.size_bytes != MODULE_BYTES) {
			od_flash_nor_deinit();
			return OD_ERR_STORE_IO;
		}
	} else {
		err = u5_session();
		if (err != 0u) {
			if (err == OD_ERR_STORE_STALE) {
				s_offer[id - 1u].proof = 0u;
			}
			return err;
		}
	}
	memset(&s_lease, 0, sizeof s_lease);
	s_lease.kind = LEASE_INIT;
	s_lease.id = id;
	/* The layout inputs and carrier pins are not re-read: a config write retires the offer. */
	err = sector_reprove(id);
	if (err != 0u) {
		/* A failed close has already retired the offer: the proof no longer stands. */
		return init_drop() ? err : OD_ERR_STORE_STALE;
	}
	memset(out, 0, sizeof *out);
	evidence(&out->evidence, id, module ? s_module.uid : s_carrier.uid,
		 module ? MODULE_BYTES : CARRIER_BYTES, prefix, true);
	s_lease.reserved = next_proof();
	out->records = &s_records;
	out->next_proof = s_lease.reserved;
	return 0u;
}

/* od_records is a fixed A/B pair: each publication rewrites one whole record copy. */
bool od_store_initialize_app_reserve(const od_store_binding_t *binding, uint32_t retire_bytes,
				     uint32_t commit_bytes)
{
	return s_lease.kind == LEASE_INIT && s_lease.id == binding->id
	       && retire_bytes <= OD_STORE_RECORD_BYTES && commit_bytes <= OD_STORE_RECORD_BYTES;
}

/* The format sector still reads as it did when the owner was offered initialization. */
uint8_t od_store_initialize_app_recheck(const od_store_binding_t *binding, uint64_t proof)
{
	if (s_lease.kind != LEASE_INIT || s_lease.id != binding->id || s_lease.lost
	    || proof != s_offer[binding->id - 1u].proof) {
		return OD_ERR_STORE_STALE;
	}
	return sector_reprove(binding->id);
}

/* Protocol 12.3's erase and verification order, through od_imgstore's format. The durable marker
 * is the unadopted store record initialize_begin wrote before this runs: the parts are soldered,
 * so a cut leaves an offline layout for fresh consent and no separate phase record is kept. */
uint8_t od_store_initialize_app_format(const od_store_binding_t *binding,
				       const od_store_initialize_lease_t *lease)
{
	const bool module = binding->id == OD_STORE_NORDIC_MODULE_ID;
	uint8_t prefix[OD_IMGSTORE_PREFIX_SIZE];
	od_imgstore_info_t g;

	(void)lease;
	if (s_lease.kind != LEASE_INIT || s_lease.id != binding->id || s_lease.lost
	    || !intended_layout(binding->id, prefix, &g)) {
		return OD_ERR_STORE_IO;
	}
	/* Whatever this location held is gone from here on. */
	s_offer[binding->id - 1u].proof = 0u;
	s_staged.valid = false;
	if (module) {
		od_flash_nor_deinit();
		if (!od_imgstore_initialize(&s_module_pins, s_identity_crc, s_frame_bytes)) {
			return OD_ERR_STORE_IO;
		}
		od_flash_store_mounted();
		s_module.inspected = OD_IMGSTORE_INSPECT_COMPATIBLE;
		memcpy(s_module.prefix, prefix, sizeof prefix);
		return 0u;
	}
	/* The snapshot that issued the offer left the part's identity, unique ID and pins in
	 * s_carrier, with no proof or nonce; the new layout completes it. */
	if (!od_imgstore_ctx_initialize(&s_u5_ctx, ROUTE_CARRIER, s_identity_crc, s_frame_bytes,
					true)) {
		return OD_ERR_STORE_IO;
	}
	s_carrier.valid = true;
	s_carrier.geometry = *od_imgstore_ctx_status(&s_u5_ctx);
	memcpy(s_carrier.prefix, prefix, sizeof prefix);
	return 0u;
}

void od_store_initialize_app_finish(const od_store_binding_t *binding, uint64_t nonce,
				    bool invalidate)
{
	const uint64_t reserved = s_lease.reserved;
	const bool lost = s_lease.lost;
	const bool module = binding->id == OD_STORE_NORDIC_MODULE_ID;

	if (s_lease.kind != LEASE_INIT || s_lease.id != binding->id) {
		return;
	}
	const bool closed = init_drop();
	if (nonce != 0u && !lost && closed) {
		if (module && od_imgstore_status()->mounted) {
			s_module.proof = reserved;
			s_module.nonce = nonce;
		} else if (!module && s_carrier.valid) {
			s_carrier.proof = reserved;
			s_carrier.nonce = nonce;
		}
#if OD_STORE_ORDERED_NAV
		/* Ordered navigation reads the cached snapshot: give it the new incarnation. */
		od_store_inventory_snapshot_t fresh;
		(void)od_store_inventory_app_snapshot(binding, &fresh);
#endif
	} else if (invalidate || nonce != 0u || lost) {
		s_offer[binding->id - 1u].proof = 0u;
		if (module) {
			module_retire();
		} else {
			carrier_lost();
		}
	}
}

/* ---- uploads ----------------------------------------------------------------------------- */

static bool panel_shape(uint16_t *w, uint16_t *h, uint8_t *scheme)
{
	const struct od_config *cfg = opendisplay_get_global_config();

	if (cfg == NULL || !cfg->loaded || cfg->display_count == 0u) {
		return false;
	}
	*w = cfg->displays[0].pixel_width;
	*h = cfg->displays[0].pixel_height;
	*scheme = cfg->displays[0].color_scheme;
	return true;
}

uint8_t od_store_write_app_acquire(const od_store_binding_t *binding, uint64_t proof,
				   od_store_write_lease_t *out)
{
	const uint8_t err = lease_take(LEASE_WRITE, binding, proof, &out->evidence, &out->nonce);

	if (err == 0u) {
		out->records = &s_records;
	}
	return err;
}

bool od_store_write_app_current(void)
{
	return s_lease.kind == LEASE_WRITE && lease_current();
}

uint8_t od_store_write_app_open(uint8_t slot, uint32_t frame_bytes)
{
	uint16_t w, h;
	uint8_t scheme;
	bool ok;

	if (s_lease.kind != LEASE_WRITE || s_lease.opened || frame_bytes != s_frame_bytes
	    || !panel_shape(&w, &h, &scheme)) {
		return OD_ERR_STORE_IO;
	}
	ok = s_lease.id == OD_STORE_NORDIC_MODULE_ID
		     ? od_store_begin(slot, w, h, scheme, 1u, frame_bytes)
		     : od_imgstore_ctx_begin(&s_u5_ctx, slot, w, h, scheme, 1u, frame_bytes);
	if (!ok) {
		return lease_current() ? OD_ERR_STORE_IO : OD_ERR_STORE_STALE;
	}
	s_lease.opened = true;
	s_lease.slot = slot;
	return 0u;
}

bool od_store_write_app_write(od_span_t data)
{
	if (s_lease.kind != LEASE_WRITE || !s_lease.opened || s_lease.committed) {
		return false;
	}
	if (!(s_lease.id == OD_STORE_NORDIC_MODULE_ID ? od_store_write(data.p, (uint32_t)data.n)
						      : od_imgstore_ctx_write(&s_u5_ctx, data))) {
		return false;
	}
	s_lease.crc = od_imgstore_crc32(s_lease.crc, data.p, (uint32_t)data.n);
	return true;
}

bool od_store_write_app_commit(void)
{
	od_store_slot_t slot;
	uint32_t digest = 0u;
	uint32_t held = 0u;
	const bool module = s_lease.id == OD_STORE_NORDIC_MODULE_ID;
	bool ok;

	if (s_lease.kind != LEASE_WRITE || !s_lease.opened || s_lease.committed) {
		return false;
	}
	/* The payload the part holds is the payload sent, before the header publishes its digest. */
	ok = module ? od_imgstore_written_crc(&held) : od_imgstore_ctx_written_crc(&s_u5_ctx, &held);
	if (!ok || held != s_lease.crc) {
		return false;
	}
	ok = module ? od_store_finish(&digest) : od_imgstore_ctx_finish(&s_u5_ctx, &digest);
	if (!ok) {
		return false;
	}
	/* Finish does not read its header back. VALID decodes only under the header's own check,
	 * which covers the digest and length finish wrote. */
	ok = (module ? od_store_slot(s_lease.slot, &slot)
		     : od_imgstore_ctx_slot(&s_u5_ctx, s_lease.slot, &slot))
	     && slot.state == OD_SLOT_VALID;
	s_lease.committed = ok;
	return ok;
}

void od_store_write_app_release(bool cleanup, bool invalidate)
{
	if (s_lease.kind != LEASE_WRITE) {
		return;
	}
	/* An uncommitted slot is left WRITING, which reads as free; abort writes nothing, so it is
	 * the same with cleanup clear. */
	(void)cleanup;
	if (s_lease.opened && !s_lease.committed) {
		if (s_lease.id == OD_STORE_NORDIC_MODULE_ID) {
			od_store_abort();
		} else {
			od_imgstore_ctx_abort(&s_u5_ctx);
		}
	}
	if (invalidate || s_lease.lost) {
		retire_leased();
	}
	(void)lease_drop();
}

/* ---- erase ------------------------------------------------------------------------------- */

uint8_t od_store_erase_app_open(const od_store_binding_t *binding, uint64_t proof,
				od_store_erase_lease_t *out)
{
	const uint8_t err = lease_take(LEASE_ERASE, binding, proof, &out->evidence, &out->nonce);

	if (err == 0u) {
		out->records = &s_records;
	}
	return err;
}

/* No named files or protected indices on either part. */
uint8_t od_store_erase_app_check(const od_store_binding_t *binding, uint8_t slot)
{
	(void)slot;
	if (s_lease.kind != LEASE_ERASE || s_lease.id != binding->id) {
		return OD_ERR_STORE_IO;
	}
	return lease_current() ? 0u : OD_ERR_STORE_STALE;
}

static const od_imgstore_info_t *leased_geometry(void)
{
	return s_lease.id == OD_STORE_NORDIC_MODULE_ID ? od_imgstore_status()
						       : od_imgstore_ctx_status(&s_u5_ctx);
}

/* The whole slot, then every byte of it read back erased. */
static uint8_t erase_one(uint8_t slot)
{
	const bool module = s_lease.id == OD_STORE_NORDIC_MODULE_ID;
	const od_imgstore_info_t *g = leased_geometry();
	bool ok;

	ok = module ? od_store_erase(slot) : od_imgstore_ctx_erase(&s_u5_ctx, slot);
	if (!ok || range_state(module, od_imgstore_slot_address(g, slot), g->slot_stride)
			   != RANGE_ERASED) {
		return lease_current() ? OD_ERR_STORE_IO : OD_ERR_STORE_STALE;
	}
	return 0u;
}

uint8_t od_store_erase_app_slot(const od_store_binding_t *binding, uint8_t slot)
{
	if (s_lease.kind != LEASE_ERASE || s_lease.id != binding->id) {
		return OD_ERR_STORE_IO;
	}
	return erase_one(slot);
}

uint8_t od_store_erase_app_all(const od_store_binding_t *binding)
{
	const bool module = binding->id == OD_STORE_NORDIC_MODULE_ID;
	const od_imgstore_info_t *g;

	if (s_lease.kind != LEASE_ERASE || s_lease.id != binding->id) {
		return OD_ERR_STORE_IO;
	}
	/* What od_imgstore's erase-all does, each slot's header sector, with the sector read back
	 * erased after it. */
	g = leased_geometry();
	for (uint8_t i = 0u; i < g->slot_count; i++) {
		const uint32_t addr = od_imgstore_slot_address(g, i);

		if (!erase_sector(module, addr)
		    || range_state(module, addr, OD_NOR_SECTOR_SIZE) != RANGE_ERASED) {
			return lease_current() ? OD_ERR_STORE_IO : OD_ERR_STORE_STALE;
		}
	}
	return 0u;
}

uint8_t od_store_erase_app_finish(const od_store_binding_t *binding)
{
	bool lost;

	if (s_lease.kind != LEASE_ERASE || s_lease.id != binding->id) {
		return OD_ERR_STORE_IO;
	}
	lost = s_lease.lost || !lease_current();
	if (lost) {
		retire_leased();
	}
	if (!lease_drop()) {
		return OD_ERR_STORE_IO;
	}
	return lost ? OD_ERR_STORE_STALE : 0u;
}

/* ---- display ----------------------------------------------------------------------------- */

/* A held lease, a legacy upload, or a transfer that owns the panel. */
bool od_store_display_app_busy(void)
{
	return s_lease.kind != LEASE_NONE || od_store_storing() || od_xfer_active();
}

static bool open_slot(uint8_t id, uint8_t index, od_store_slot_t *out)
{
	return s_open_id == id && od_store_inventory_app_slot(index, out);
}

uint8_t od_store_display_app_check(const od_store_display_identity_t *image)
{
	od_store_slot_t slot;
	uint16_t w, h;
	uint8_t scheme;

	if (!open_slot(image->ref.store_id, image->ref.slot, &slot)) {
		return OD_ERR_STORE_IO;
	}
	if (!panel_shape(&w, &h, &scheme) || slot.state != OD_SLOT_VALID || slot.width != w
	    || slot.height != h || slot.colour_scheme != scheme || slot.payload_len != s_frame_bytes
	    || slot.pass_count != 1u || slot.digest != image->digest) {
		return OD_ERR_STORE_CONFLICT;
	}
	return 0u;
}

static bool staged_fetch(uint32_t offset, uint8_t *dst, uint32_t len)
{
	if (!s_staged.valid || s_open_id != s_staged.id) {
		return false;
	}
	if (s_staged.id == OD_STORE_NORDIC_MODULE_ID) {
		return od_store_read(s_staged.slot, offset, dst, len);
	}
	return s_u5_bound
	       && od_imgstore_ctx_read(&s_u5_ctx, s_staged.slot, offset, od_mut_span_make(dst, len));
}

/* In order only, so the bytes the panel takes are the bytes the CRC covers. */
bool od_store_nordic_staged_read(uint32_t offset, uint8_t *dst, uint32_t len)
{
	if (offset != s_staged.streamed || len > s_staged.len - offset
	    || !staged_fetch(offset, dst, len)) {
		s_staged.valid = false;
		return false;
	}
	s_staged.crc = od_imgstore_crc32(s_staged.crc, dst, len);
	s_staged.streamed += len;
	return true;
}

/* Every byte streamed, under the slot's digest. Checked after the panel has the frame and
 * before its refresh: bytes changed since prepare are never shown. */
bool od_store_nordic_staged_verified(void)
{
	s_staged.valid = s_staged.valid && s_staged.streamed == s_staged.len
			 && s_staged.crc == s_staged.digest;
	return s_staged.valid;
}

/* The whole payload against the digest its header carries, before the panel is touched. */
bool od_store_display_app_prepare(const od_store_display_identity_t *image)
{
	static uint8_t chunk[256];
	od_store_slot_t slot;
	uint32_t crc = 0u;

	s_staged.valid = false;
	if (od_store_display_app_check(image) != 0u
	    || !open_slot(image->ref.store_id, image->ref.slot, &slot)) {
		return false;
	}
	s_staged.valid = true;
	s_staged.id = image->ref.store_id;
	s_staged.slot = image->ref.slot;
	s_staged.len = slot.payload_len;
	s_staged.digest = slot.digest;
	s_staged.streamed = 0u;
	s_staged.crc = 0u;
	for (uint32_t off = 0u; off < slot.payload_len; off += sizeof chunk) {
		const uint32_t n = slot.payload_len - off < sizeof chunk ? slot.payload_len - off
									 : (uint32_t)sizeof chunk;
		if (!staged_fetch(off, chunk, n)) {
			s_staged.valid = false;
			return false;
		}
		crc = od_imgstore_crc32(crc, chunk, n);
	}
	s_staged.valid = crc == slot.digest;
	return s_staged.valid;
}

bool od_store_display_app_draw_pass(const od_store_display_identity_t *image, uint8_t pass)
{
	if (pass != 0u || !s_staged.valid || s_staged.id != image->ref.store_id
	    || s_staged.slot != image->ref.slot || s_staged.streamed != 0u) {
		return false;
	}
	return opendisplay_display_draw_staged(s_staged.len);
}

void od_store_display_app_finish(void)
{
	s_staged.valid = false;
}

/* ---- physical factory reset -------------------------------------------------------------- */

static void reset_unpin(void)
{
	if (s_reset_pinned == OD_STORE_NORDIC_CARRIER_ID) {
		if (!u5_close()) {
			carrier_lost();
		}
	} else if (s_reset_pinned == OD_STORE_NORDIC_MODULE_ID) {
		od_flash_store_sleep();
		if (!od_imgstore_status()->mounted) {
			od_flash_nor_deinit();
		}
	}
	s_reset_pinned = OD_STORE_ID_NONE;
}

bool od_store_reset_app_acquire(void)
{
	if (!lease_free()) {
		return false;
	}
	memset(&s_lease, 0, sizeof s_lease);
	s_lease.kind = LEASE_RESET;
	return true;
}

void od_store_reset_app_release(void)
{
	if (s_lease.kind != LEASE_RESET) {
		return;
	}
	reset_unpin();
	memset(&s_lease, 0, sizeof s_lease);
	/* A reset left in progress or incomplete blocks the module it did not scrub. */
	module_quarantine();
}

/* The module with the bus open and the part awake: through the legacy wake when a layout is
 * mounted, else the singleton probed afresh. False when the part does not answer. */
static bool module_reach(od_flash_nor_info_t *nor)
{
	if (od_imgstore_status()->mounted) {
		od_flash_store_wake();
		if (!od_flash_store_awake()) {
			return false;
		}
		*nor = *od_flash_nor_info();
		return nor->present;
	}
	s_module_parked = false;
	return od_flash_nor_init(&s_module_pins, nor);
}

/* Fresh read-only evidence for the module, whatever its contents. With provisioned set, also
 * whether the part holds anything at all: a damaged or foreign layout over image bytes is as much
 * in scope for the reset as an intact one, so only a part read back wholly erased is left out. */
static bool module_fresh(od_store_evidence_t *ev, bool *provisioned)
{
	od_flash_nor_info_t nor;
	uint8_t jedec[3];
	uint8_t uid[16];
	uint8_t prefix[OD_IMGSTORE_PREFIX_SIZE];

	s_reset_pinned = OD_STORE_NORDIC_MODULE_ID;
	if (!module_reach(&nor) || nor.size_bytes != MODULE_BYTES || !module_read_ids(jedec, uid)
	    || jedec[0] != nor.manufacturer || jedec[1] != nor.mem_type
	    || jedec[2] != nor.capacity_code || !od_flash_nor_read(0u, prefix, sizeof prefix)) {
		return false;
	}
	if (provisioned != NULL) {
		const range_t state = range_state(true, 0u, MODULE_BYTES);

		if (state == RANGE_IO) {
			return false;
		}
		*provisioned = state == RANGE_DIRTY;
	}
	evidence(ev, OD_STORE_NORDIC_MODULE_ID, uid, MODULE_BYTES, prefix, true);
	return true;
}

uint8_t od_store_reset_app_inventory(od_store_evidence_t out[OD_STORE_RECORD_ACTIVE_MAX],
				     size_t *count)
{
	bool provisioned;

	*count = 0u;
	if (s_lease.kind != LEASE_RESET) {
		return OD_ERR_STORE_BUSY;
	}
	reset_unpin();
	/* The module is the only implicit store: U5 holds images only once adopted, and adoption
	 * records it. */
	const bool proven = module_fresh(&out[0], &provisioned);
	reset_unpin();
	if (!proven) {
		return OD_ERR_STORE_RECOVERY;
	}
	*count = provisioned ? 1u : 0u;
	return 0u;
}

uint8_t od_store_reset_app_probe(size_t candidate, od_store_evidence_t *current)
{
	const struct od_board_carrier_nor *nor = od_carrier_pins_declared(opendisplay_get_global_config());
	uint8_t jedec[3];
	uint8_t prefix[OD_IMGSTORE_PREFIX_SIZE];
	uint8_t uid[16];

	memset(current, 0, sizeof *current);
	if (s_lease.kind != LEASE_RESET) {
		return OD_STORE_RESET_UNPROVEN;
	}
	reset_unpin();
	current->backend = OD_STORE_BACKEND_RAW;
	if (candidate == 0u) {
		current->id = OD_STORE_NORDIC_MODULE_ID;
		return module_fresh(current, NULL) ? OD_STORE_RESET_PENDING : OD_STORE_RESET_UNPROVEN;
	}
	if (candidate != 1u) {
		return OD_STORE_RESET_SCAN_END;
	}
	current->id = OD_STORE_NORDIC_CARRIER_ID;
	if (nor == NULL) {
		return OD_STORE_RESET_ABSENT;
	}
	if (!module_park() || od_carrier_nor_state() != OD_CARRIER_NOR_CLOSED
	    || od_carrier_nor_open() != OD_CARRIER_NOR_OK) {
		return OD_STORE_RESET_UNPROVEN;
	}
	s_reset_pinned = OD_STORE_NORDIC_CARRIER_ID;
	s_u5_epoch = od_rail_power_epoch();
	if (!carrier_read_evidence(jedec, prefix) || !od_carrier_nor_unique_id(uid)) {
		reset_unpin();
		return OD_STORE_RESET_UNPROVEN;
	}
	evidence(current, OD_STORE_NORDIC_CARRIER_ID, uid, CARRIER_BYTES, prefix, true);
	return OD_STORE_RESET_PENDING;
}

/* Erase every sector of the pinned part, then read every byte back as FF. */
static uint8_t scrub_part(bool module, uint32_t bytes)
{
	for (uint32_t addr = 0u; addr < bytes; addr += OD_NOR_SECTOR_SIZE) {
		od_watchdog_app_service();
		if (!erase_sector(module, addr)) {
			return module || u5_held() ? OD_STORE_RESET_IO : OD_STORE_RESET_UNPROVEN;
		}
	}
	return range_state(module, 0u, bytes) == RANGE_ERASED ? OD_STORE_RESET_VERIFIED
							      : OD_STORE_RESET_IO;
}

uint8_t od_store_reset_app_scrub(const od_store_evidence_t *current)
{
	const struct od_board_carrier_nor *nor = od_carrier_pins_declared(opendisplay_get_global_config());
	od_hal_spi_pins_t pins;
	uint8_t outcome;

	if (s_lease.kind != LEASE_RESET || current == NULL || current->id != s_reset_pinned) {
		return OD_STORE_RESET_UNPROVEN;
	}
	if (current->id == OD_STORE_NORDIC_MODULE_ID) {
		outcome = scrub_part(true, MODULE_BYTES);
		/* The legacy layout went with the medium: the next mount reads the part again. */
		od_imgstore_unmount();
		od_store_nordic_reload(0u, 0u);
		s_reset_pinned = OD_STORE_NORDIC_MODULE_ID;
		return outcome;
	}
	if (nor == NULL) {
		return OD_STORE_RESET_UNPROVEN;
	}
	pins = (od_hal_spi_pins_t){ .mosi = nor->mosi, .miso = nor->miso, .sck = nor->sck,
				    .cs = nor->cs };
	memset(&s_u5_dev, 0, sizeof s_u5_dev);
	s_u5_bound = true;
	if (s_u5_epoch != od_rail_power_epoch() || !module_park() || !u5_held()
	    || !od_flash_nor_device_init(&s_u5_dev, &pins)) {
		memset(&s_u5_dev, 0, sizeof s_u5_dev);
		s_u5_bound = false;
		return OD_STORE_RESET_UNPROVEN;
	}
	outcome = scrub_part(false, CARRIER_BYTES);
	carrier_lost();
	return outcome;
}
#endif /* QUALIFIED */
