#ifndef OD_SD_ESP_H
#define OD_SD_ESP_H

#include <stdint.h>

#ifndef OD_SD_TRANSACTION_GUARD
#define OD_SD_TRANSACTION_GUARD 0
#endif

#ifndef OD_SD_SELF_CHECK
#define OD_SD_SELF_CHECK 0
#endif

/* Main-loop/boot task only. Yield before replacing globalConfig, then reload. */
void od_sd_esp_reload();
void od_sd_esp_poll(uint32_t now_ms);
uint32_t od_sd_esp_card_changes();

/* Open the card afresh. Yield aborts an open store upload. Close other FatFs objects first.
 * The returned drive prefix remains valid until yield. For factory reset, no_store reports
 * an absent card or unsupported filesystem separately from a mount failure. */
enum class od_sd_mount_intent : uint8_t { ReadOnly, Upload, Modify };

const char *od_sd_esp_mount(bool store_transaction, bool *no_store = nullptr);
const char *od_sd_esp_mount(od_sd_mount_intent intent, bool *no_store = nullptr);
void od_sd_esp_yield();

/* Guard availability is a socket property. A modifying mount latches removal
 * and binds its own fresh CID. A failed check revokes further disk I/O. */
bool od_sd_esp_guard_available();
bool od_sd_esp_guarded();
bool od_sd_esp_check_continuity();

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
bool od_sd_esp_io_failed();
bool od_sd_esp_mounted_present();
bool od_sd_esp_transaction_active();

void od_sd_esp_prepare_panel();
bool od_sd_esp_cut_unprimed_native_panel();
bool od_sd_esp_owns_idle_pin(uint8_t pin);
void od_sd_esp_hold_for_sleep();

#if OD_SD_SELF_CHECK
void od_sd_esp_self_check();
#endif

#endif
