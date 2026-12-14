/* od_caps.h -- compile-time facts declared by a target.
 *
 * Defaults preserve the fully capable profile. A target that omits a subsystem must say so on
 * its compile line; shared code derives sizing and reservation consequences from these facts.
 * Capabilities never remove opcode routes or od_cmd_app hooks -- every target still has to state
 * its wire behaviour for every canonical command.
 */

#ifndef OD_CAPS_H
#define OD_CAPS_H

#ifndef OD_CAP_PIPE
#define OD_CAP_PIPE 1
#endif

#ifndef OD_CAP_PARTIAL
#define OD_CAP_PARTIAL 1
#endif

#ifndef OD_CAP_RXQ
#define OD_CAP_RXQ 1
#endif

#ifndef OD_CAP_DUAL_CS
#define OD_CAP_DUAL_CS 1
#endif

#ifndef OD_CAP_NFC
#define OD_CAP_NFC 1
#endif

/* External SPI NOR image store (od_imgstore + od_flash_nor over od_hal_spi).
 *
 * DEFAULT OFF, unlike the capabilities above. Those gate behaviour every target can perform;
 * this one needs a flash chip on known pins and a target implementation of od_hal_spi, and a
 * build that has neither must not route opcodes it cannot answer. Only efr32bg22-slc turns it
 * on today. */
#ifndef OD_CAP_IMGSTORE
#define OD_CAP_IMGSTORE 0
#endif

/* Compile caller-owned raw store contexts without enabling any new backend. */
#ifndef OD_RAW_STORE_CONTEXTS
#define OD_RAW_STORE_CONTEXTS 0
#endif

/* Board-defined store locations. SD sockets require a separate opt-in. */
#ifndef OD_STORE_REGISTRY
#define OD_STORE_REGISTRY 0
#endif
#ifndef OD_STORE_CONFIG_BINDINGS
#define OD_STORE_CONFIG_BINDINGS 0
#endif
#if OD_STORE_CONFIG_BINDINGS && !OD_STORE_REGISTRY
#error "Configured storage bindings require a registry"
#endif
#ifndef OD_STORE_REGISTRY_SD
#define OD_STORE_REGISTRY_SD 0
#endif
#ifndef OD_STORE_SD_EXCLUDED
#define OD_STORE_SD_EXCLUDED 0
#endif
#if OD_STORE_REGISTRY_SD && (!OD_STORE_REGISTRY || OD_STORE_SD_EXCLUDED)
#error "SD bindings require a registry on a target with SD support"
#endif

/* Read-only qualified store inventory on a build with board-approved inspection adapters. */
#ifndef OD_CAP_STORE_INVENTORY
#define OD_CAP_STORE_INVENTORY 0
#endif
#ifndef OD_CAP_STORE_RESET_REPORT
#define OD_CAP_STORE_RESET_REPORT 0
#endif
#if OD_CAP_STORE_INVENTORY && !OD_STORE_REGISTRY
#error "Store inventory requires a store registry"
#endif
#if OD_CAP_STORE_RESET_REPORT && !OD_CAP_STORE_INVENTORY
#error "Store reset reporting requires store inventory"
#endif
#ifndef OD_CAP_STORE_DISPLAY
#define OD_CAP_STORE_DISPLAY 0
#endif
#if OD_CAP_STORE_DISPLAY && !OD_CAP_STORE_INVENTORY
#error "Qualified display requires store inventory"
#endif

/* Durable store identity and reset evidence; requires a reset-surviving NVS object. */
#ifndef OD_STORE_RECORDS
#define OD_STORE_RECORDS 0
#endif

/* Physical reset coordinator. Requires proof and scrub adapters for each approved route. */
#ifndef OD_STORE_FACTORY_RESET
#define OD_STORE_FACTORY_RESET 0
#endif
#if OD_STORE_FACTORY_RESET && !OD_STORE_RECORDS
#error "Multi-store factory reset requires durable store records"
#endif
/* Explicit owner adoption requires qualified inventory and durable physical reset.
 * OD_SEC2 defaults to 1 in od_cfg_policy.h. */
#ifndef OD_CAP_STORE_ADOPT
#define OD_CAP_STORE_ADOPT 0
#endif
#if OD_CAP_STORE_ADOPT && \
    (!OD_CAP_STORE_INVENTORY || !OD_STORE_FACTORY_RESET || (defined(OD_SEC2) && !OD_SEC2))
#error "Store adoption requires qualified inventory, physical reset and SEC2"
#endif
/* Owner-confirmed initialization of board-approved raw regions, with adoption's guarantees. */
#ifndef OD_CAP_STORE_INITIALIZE
#define OD_CAP_STORE_INITIALIZE 0
#endif
#if OD_CAP_STORE_INITIALIZE && !OD_CAP_STORE_ADOPT
#error "Store initialization requires store adoption"
#endif
/* Owner erase of one slot, or of every slot, in one adopted store. */
#ifndef OD_CAP_STORE_ERASE
#define OD_CAP_STORE_ERASE 0
#endif
#if OD_CAP_STORE_ERASE && !OD_CAP_STORE_ADOPT
#error "Qualified erase requires store adoption"
#endif
/* STORE WRITE_START for ordinary Direct and PIPE uploads into an adopted store. */
#ifndef OD_CAP_STORE_WRITE
#define OD_CAP_STORE_WRITE 0
#endif
#if OD_CAP_STORE_WRITE && !OD_CAP_STORE_ADOPT
#error "Qualified uploads require store adoption"
#endif
#ifndef OD_CAP_STORE_RESET_RETRY
#define OD_CAP_STORE_RESET_RETRY 0
#endif
#ifndef OD_CAP_STORE_RETIRE
#define OD_CAP_STORE_RETIRE 0
#endif
#if (OD_CAP_STORE_RESET_RETRY || OD_CAP_STORE_RETIRE) && \
    (!OD_STORE_FACTORY_RESET || !OD_CAP_STORE_RESET_REPORT)
#error "Store reset recovery actions require physical reset and durable reporting"
#endif

/* The 0xB2 action table: CMD_ACTION_INFO / CMD_ACTION_FIRE routed, od_action.c and
 * od_cmd_action.c linked (APP_ACTION). Defaults to the image store's setting, so a target with an
 * image store keeps routing both opcodes; ESP32 sets it without one, and there an entry naming
 * OD_EFF_DISPLAY_SLOT loads as inactive. */
#ifndef OD_CAP_ACTION
#define OD_CAP_ACTION OD_CAP_IMGSTORE
#endif

/* Opt in on targets with an image store and a local action runner. */
#ifndef OD_CAP_SLIDESHOW
#define OD_CAP_SLIDESHOW 0
#endif
#ifndef OD_CAP_WAKE_ACTION
#define OD_CAP_WAKE_ACTION 0
#endif
#if OD_CAP_SLIDESHOW && (!OD_CAP_ACTION || !OD_CAP_IMGSTORE)
#error "OD_CAP_SLIDESHOW needs OD_CAP_ACTION and OD_CAP_IMGSTORE"
#endif

/* Ordered source configuration and status. Wire discovery also requires ordered navigation. */
#ifndef OD_STORE_SLIDESHOW
#define OD_STORE_SLIDESHOW 0
#endif
#if OD_STORE_SLIDESHOW && !OD_CAP_STORE_INVENTORY
#error "Ordered source preferences require qualified store inventory"
#endif
#ifndef OD_STORE_ORDERED_NAV
#define OD_STORE_ORDERED_NAV 0
#endif
#if OD_STORE_ORDERED_NAV && (!OD_STORE_SLIDESHOW || !OD_CAP_SLIDESHOW || !OD_CAP_STORE_DISPLAY)
#error "Ordered navigation requires source preferences, local slideshow and qualified display"
#endif

/* Backends that can distinguish a stale candidate from a stopped selection. */
#ifndef OD_CAP_GROUP_SELECTION
#define OD_CAP_GROUP_SELECTION 0
#endif
#if OD_CAP_GROUP_SELECTION && !OD_CAP_SLIDESHOW
#error "OD_CAP_GROUP_SELECTION needs OD_CAP_SLIDESHOW"
#endif

/* CMD_DRIVE_WRITE_START (0x0085): full-frame write naming a config-declared drive mode.
 *
 * DEFAULT OFF for the same reason as OD_CAP_IMGSTORE: it is answerable only by a target whose
 * display path is driven from config drive packets (0xAE-0xB1) and can run a mode's declared
 * pass count. A target without that must leave the opcode unrouted rather than claim one it
 * cannot honour. Unrouted means OD_FRAME_UNKNOWN_OPCODE: od_dispatch logs it and answers
 * [FF][cmd_lo], and gives it no activity stamp, so unknown-command traffic cannot hold
 * an exclusive link open.
 *
 * The protocol header calls this Silabs-first; every target sets it (ESP32 and Nordic through
 * od_epd_cfg, BG22 through its own adapter). The spec and the error namespace are already in shared/protocol; this gates the routing. */
#ifndef OD_CAP_DRIVE_WRITE
#define OD_CAP_DRIVE_WRITE 0
#endif

#ifndef OD_CAP_PANEL_CANDIDATES
#define OD_CAP_PANEL_CANDIDATES 0
#endif

/* CMD_SPI_RAW (0x0084): debug/bring-up escape hatch that clocks the panel SPI bus directly.
 *
 * DEFAULT OFF, and the default matters more here than for the other caps. The opcode BYPASSES
 * EVERY DRIVER-LEVEL SAFETY CHECK: a malformed sequence can leave the panel powered, mid-refresh
 * or driven with a DC-imbalanced waveform, which degrades e-paper permanently. A target that
 * does not need it should not route it; an unrouted opcode gets [FF][cmd_lo].
 *
 * It is not a security hole on its own -- the handler sits in the ordinary dispatch table and so
 * inherits the session gate, meaning an unauthenticated caller gets RESP_AUTH_REQUIRED and never
 * reaches it. The protocol marks it Silabs-only; this firmware routes it on every target, and
 * each needs the display's drive packets in config before OPEN succeeds. */
/* A displayed etag (od_xfer_app_displayed_etag): the id of the frame the glass shows, set by
 * 0x0072 END's new_etag and cleared by anything else that draws. 0x0076/0x0080 partials and the
 * 0x0085 ETAG flag (protocol 2.5) check against it, so every target with either keeps one. */
#ifndef OD_CAP_DISPLAYED_ETAG
#define OD_CAP_DISPLAYED_ETAG (OD_CAP_PARTIAL || OD_CAP_DRIVE_WRITE)
#endif

#ifndef OD_CAP_SPI_RAW
#define OD_CAP_SPI_RAW 0
#endif

/* CMD_SPI_RAW's GPIO sub-opcode (od_spi_raw_app.h): set and read any pin the target allows, for
 * finding a board's power switches, strap pins and leakage without a firmware rebuild. Needs
 * OD_CAP_SPI_RAW; a target that sets it implements opendisplay_display_spi_raw_gpio(). */
#ifndef OD_CAP_SPI_RAW_GPIO
#define OD_CAP_SPI_RAW_GPIO 0
#endif
#if OD_CAP_SPI_RAW_GPIO && !OD_CAP_SPI_RAW
#error "OD_CAP_SPI_RAW_GPIO needs OD_CAP_SPI_RAW"
#endif

/* CMD_READ_IDENT (0x0046): plaintext panel identity, routed pre-gate like FIRMWARE_VERSION.
 *
 * DEFAULT OFF: the protocol lists it as Silabs-only with the other families "pending
 * adoption", and the response carries a fw_target value each family must answer for itself.
 * A target enabling it implements od_cmd_app_read_ident(). */
#ifndef OD_CAP_READ_IDENT
#define OD_CAP_READ_IDENT 0
#endif

#ifndef OD_XFER_DIRECT_AUTO_END
#define OD_XFER_DIRECT_AUTO_END 0
#endif

#if (OD_CAP_PIPE != 0) && (OD_CAP_PIPE != 1)
#error "OD_CAP_PIPE must be 0 or 1"
#endif
#if (OD_CAP_PARTIAL != 0) && (OD_CAP_PARTIAL != 1)
#error "OD_CAP_PARTIAL must be 0 or 1"
#endif
#if (OD_CAP_RXQ != 0) && (OD_CAP_RXQ != 1)
#error "OD_CAP_RXQ must be 0 or 1"
#endif
#if (OD_CAP_DUAL_CS != 0) && (OD_CAP_DUAL_CS != 1)
#error "OD_CAP_DUAL_CS must be 0 or 1"
#endif
#if (OD_CAP_NFC != 0) && (OD_CAP_NFC != 1)
#error "OD_CAP_NFC must be 0 or 1"
#endif
#if OD_CAP_PARTIAL && !OD_CAP_DISPLAYED_ETAG
#error "OD_CAP_PARTIAL needs OD_CAP_DISPLAYED_ETAG"
#endif
#if (OD_CAP_READ_IDENT != 0) && (OD_CAP_READ_IDENT != 1)
#error "OD_CAP_READ_IDENT must be 0 or 1"
#endif
#if (OD_XFER_DIRECT_AUTO_END != 0) && (OD_XFER_DIRECT_AUTO_END != 1)
#error "OD_XFER_DIRECT_AUTO_END must be 0 or 1"
#endif

#endif /* OD_CAPS_H */
