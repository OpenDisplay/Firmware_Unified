#ifndef OD_SD_ESP_H
#define OD_SD_ESP_H

#include <stdint.h>

#ifndef OD_SD_TRANSACTION_GUARD
#define OD_SD_TRANSACTION_GUARD 0
#endif

#ifndef OD_SD_SELF_CHECK
#define OD_SD_SELF_CHECK 0
#endif

/* Main-loop/boot task only. Confirm quiescence before replacing globalConfig. */
void od_sd_esp_reload();
void od_sd_esp_poll(uint32_t now_ms);
uint32_t od_sd_esp_card_changes();
#if OD_ESP32_STORE_COEXISTENCE
/* Counts the detect pin settling on a card, including the first settled sample after boot. */
uint32_t od_sd_esp_card_insertions();
#endif

/* Open the card afresh. Yield aborts an open store upload. Close other FatFs objects first.
 * The returned drive prefix remains valid until yield. When requested, no_store reports an
 * absent card or unsupported filesystem separately from a mount failure. */
enum class od_sd_mount_intent : uint8_t { ReadOnly, Upload, Modify };

const char *od_sd_esp_mount(bool store_transaction, bool *no_store = nullptr);
const char *od_sd_esp_mount(od_sd_mount_intent intent, bool *no_store = nullptr);
void od_sd_esp_yield();
/* Abort any open upload and finish releasing the socket. A false result
 * retains ownership and bars panel, sleep and config handoff. */
bool od_sd_esp_quiesce();

/* Guard availability is a socket property. A modifying mount latches removal
 * and binds its own fresh CID. A failed check revokes further disk I/O. */
bool od_sd_esp_guard_available();
bool od_sd_esp_guarded();
bool od_sd_esp_check_continuity();
#if OD_SD_TRANSACTION_GUARD
/* With no file open on a guarded mount: wait for pending writes, drop the FatFs volume and its
 * sector window, mount it again on the same card without reinitializing the device, and check
 * the card ID, volume size and serial again. A failure revokes further disk I/O. */
bool od_sd_esp_remount_volume();
#endif

/* Close through the normal or discard path and report continuity/IRQ teardown.
 * Discard revokes writes before any callback can touch a stale FIL. */
bool od_sd_esp_finish();
void od_sd_esp_discard();
#if OD_SD_TRANSACTION_GUARD
/* Stop guarded disk I/O while retaining the detect IRQ claim. If power stays
 * on after the rail cut, quiesce the claim before any pad reuse or sleep. */
void od_sd_esp_discard_for_power_cut();
#endif
bool od_sd_esp_guard_quiesce();
void od_sd_esp_volume(uint64_t &capacity, uint32_t &serial);
#if OD_SD_TRANSACTION_GUARD
/* A panel transfer, session or refresh holds the shared bus; a mount now would force it off. */
bool od_sd_esp_panel_owns_bus();
/* As above, or the panel is powered idle: a mount now would send it to sleep. */
bool od_sd_esp_panel_held();
/* The socket reports a card at this moment; true without a detect pin. Touches no bus. */
bool od_sd_esp_card_present_now();
/* A display lease, opened before its first mount with no mount open. Where the detect pin has a
 * removal latch, the lease arms it and holds it across later read mounts and the panel's use of
 * the bus until release, and current is false once any removal edge was seen since arming; without
 * one, current stays true and the caller relies on the card ID and detect samples. Main task
 * only. */
bool od_sd_esp_lease_latch_arm();
bool od_sd_esp_lease_latch_current();
/* An open lease alone also covers sockets without a detect pin. */
bool od_sd_esp_lease_latched();
bool od_sd_esp_lease_latch_release();
/* The mounted card's 16 raw CID bytes. False with no usable mount. */
bool od_sd_esp_card_identity(uint8_t (&id)[16]);
/* Bracket a legacy mark probe before any writes. A failed sector read needs a fresh
 * continuity proof and, on a modifying mount, a clean FatFs volume. */
bool od_sd_esp_begin_legacy_mark();
bool od_sd_esp_end_legacy_mark(bool close_failed);
/* Clear a read error before releasing a read-only mount if the CID can still be verified. */
bool od_sd_esp_recheck_mark_read();
#endif
bool od_sd_esp_io_failed();
bool od_sd_esp_mounted_present();
bool od_sd_esp_transaction_active();
/* The socket has a detect pin, which od_sd_esp_poll() samples. */
bool od_sd_esp_detects();
/* No card is open or watched for its removal, and the panel does not use the socket's bus. */
bool od_sd_esp_idle();

bool od_sd_esp_prepare_panel();
void od_sd_esp_finish_panel();
bool od_sd_esp_cut_unprimed_native_panel();
bool od_sd_esp_owns_idle_pin(uint8_t pin);
void od_sd_esp_hold_for_sleep();

#if OD_SD_SELF_CHECK
void od_sd_esp_self_check();
#endif

#endif
