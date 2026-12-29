#include "od_sec2.h"
#include "od_claim_app.h"
#include "od_bg22_teardown.h"
#include "od_ble_claim.h"
#include "od_claim_mode.h"
#include "od_diag.h"
#include "od_fmt.h"
#include "opendisplay_ble.h"
#include "od_hal_i2c.h"
#include "od_hal_reset.h"
#include "od_nfc_app.h"
#include "opendisplay_config_parser.h"
#include "opendisplay_display.h"
#include "od_cfg_index.h"
#include "od_flash_record.h"
#include "od_net_a.h"
#include "od_net_g.h"
#include "od_cmd_flash.h"
#include "od_imgstore.h"
#include "od_xfer.h"
#include "od_action.h"
#include "opendisplay_led.h"
#include "opendisplay_pipe.h"
#include "opendisplay_constants.h"
#include "od_advert.h"
#include "od_adv_app.h"
#include "od_hal_time.h"
#include "od_health.h"
#include "nvm3_default.h"
#include "sl_memory_manager.h"
#include "app.h"
#include "app_assert.h"
#include "gatt_db.h"
#include "em_cmu.h"
#include "em_core.h"
#include "em_emu.h"
#include "em_gpio.h"
#include "em_iadc.h"
#include "em_system.h"
#include "sl_gpio.h"
#include "sl_hal_gpio.h"
#include "sl_sleeptimer.h"
#include "sl_udelay.h"
#include <stdio.h>
#include <string.h>

#define MSD_PAYLOAD_LEN        OD_ADVERT_MSD_LEN
#define OD_NAME_PREFIX         "OD"
#ifndef OD_FW_VERSION
#include "od_fw_version.h"
#define OD_FW_VERSION OD_FW_VERSION_DEFAULT
#endif
#ifndef OD_APP_VERSION
#define OD_APP_VERSION         0x0300u
#endif

static const char *fw_build_version_string(void)
{
  const char *v = OD_FW_VERSION;

  if (v == NULL || v[0] == '\0') {
    return NULL;
  }
  if (v[0] == '"') {
    v++;
  }
  if (v[0] == '\0') {
    return NULL;
  }
  return v;
}

static uint8_t fw_major_from_build_version(void)
{
  const char *v = fw_build_version_string();

  if (v == NULL) {
    return 0;
  }
  while (*v == ' ' || *v == 'v' || *v == 'V') {
    v++;
  }
  if (*v < '0' || *v > '9') {
    return 0;
  }
  unsigned maj = 0U;
  while (*v >= '0' && *v <= '9') {
    maj = maj * 10U + (unsigned)(*v - '0');
    v++;
  }
  if (maj > 255U) {
    maj = 255U;
  }
  return (uint8_t)maj;
}

static uint8_t fw_minor_from_build_version(void)
{
  const char *v = fw_build_version_string();

  if (v == NULL) {
    return 0;
  }
  while (*v == ' ' || *v == 'v' || *v == 'V') {
    v++;
  }
  while (*v >= '0' && *v <= '9') {
    v++;
  }
  if (*v != '.') {
    return 0;
  }
  v++;
  if (*v < '0' || *v > '9') {
    return 0;
  }
  unsigned min = 0U;
  while (*v >= '0' && *v <= '9') {
    min = min * 10U + (unsigned)(*v - '0');
    v++;
  }
  if (min > 255U) {
    min = 255U;
  }
  return (uint8_t)min;
}

static uint8_t fw_patch_from_build_version(void)
{
  const char *v = fw_build_version_string();

  if (v == NULL) {
    return 0;
  }
  while (*v == ' ' || *v == 'v' || *v == 'V') {
    v++;
  }
  while (*v >= '0' && *v <= '9') {
    v++;
  }
  if (*v != '.') {
    return 0;
  }
  v++;
  while (*v >= '0' && *v <= '9') {
    v++;
  }
  if (*v != '.') {
    return 0;
  }
  v++;
  if (*v < '0' || *v > '9') {
    return 0;
  }
  unsigned patch = 0U;
  while (*v >= '0' && *v <= '9') {
    patch = patch * 10U + (unsigned)(*v - '0');
    v++;
  }
  if (patch > 255U) {
    patch = 255U;
  }
  return (uint8_t)patch;
}

/* BLE adv interval in units of 0.625 ms (used when not connected / undirected adv). */
#define OD_ADV_INTERVAL_IDLE_SLOTS 1600u
#define OD_ADV_INTERVAL_BOOST_MIN    32u
#define OD_ADV_INTERVAL_BOOST_MAX    48u
#define OD_ADV_BROWNOUT_WAIT_MS       100u
#define OD_BOOT_DRAWS_MAX             3u
/* BURAM keeps a register over a brown-out. 28-31 belong to od_claim_app_silabs.c. */
#define OD_BOOT_DRAWS_REG             (BURAM->RET[27].REG)
#define OD_BOOT_DRAWS_MAGIC           0x0D5B0000u
#define OD_ADV_BOOST_MS              3000u
#define OD_MSD_UPDATE_INTERVAL_MS  30000u
#define BUTTON_ID_MASK             0x07u
#define PRESS_COUNT_MASK           0x0Fu
#define PRESS_COUNT_SHIFT          3u
#define BUTTON_STATE_SHIFT         7u
#define OD_MAX_CONNECTION_MS       300000u   /* without an accepted command */

/* OD_TNB132M_BOOT_PROBE=1 (e.g. -DOD_TNB132M_BOOT_PROBE=1): read the phone-visible
 * NDEF via TNB132M at boot and log it over RTT. Type-3 AI lives at I2C 0x48 sub=0;
 * NDEF data blocks are byte-offset reads at I2C 0x40 sub=0x10/0x20/... The tag
 * caches only AI+Nbr blocks per anchor (Nbr=2 here), so each data block read is
 * preceded by a fresh 0x48 sub=0 anchor.
 *
 * OD_TNB132M_WRITE_NDEF=1 (requires BOOT_PROBE): before the read, write a Well-Known
 * Text record containing OD_TNB132M_NDEF_TEXT (UTF-8, lang=en). Max 25 chars so the
 * record fits in AI + 2 data blocks (Nbr=2 cache). Leaves WriteFlag=0x00 and RWFlag
 * untouched so the NFC Forum "read/write" bit keeps its factory value.
 *
 * Power is still removed at end of od_nfc_init_sequence(). */
#ifndef OD_TNB132M_BOOT_PROBE
#define OD_TNB132M_BOOT_PROBE 0
#endif
#ifndef OD_TNB132M_WRITE_NDEF
#define OD_TNB132M_WRITE_NDEF 0
#endif
#ifndef OD_TNB132M_NDEF_TEXT
#define OD_TNB132M_NDEF_TEXT "OpenDisplay"
#endif

static uint8_t msd_payload[MSD_PAYLOAD_LEN];
static uint8_t msd_loop_counter;
static uint8_t dynamic_return[OD_ADVERT_DYNAMIC_LEN];
static uint8_t reboot_flag = 1u;
static bool s_config_changed;        /* od_claim_app_config_changed(): reload from the loop */
static bool s_boot_screen_deferred;  /* od_claim_mode_defer_boot_screen() held it back */
static uint8_t connection_requested = 0u;

static uint16_t g_od_pipe_char;
static uint8_t g_connection = 0xFFu;
static uint8_t s_adv_handle = 0xFFu;
static char s_dev_name[16];
static struct GlobalConfig s_od_global_config;
static uint32_t s_last_msd_refresh_ms;
static uint32_t s_adv_boost_until_ms;
/* Connectable advertising held off by opendisplay_ble_set_connectable(false), or after a brown-out by
 * od_advertising_first_start(). */
static bool s_adv_paused;
static sl_sleeptimer_timer_handle_t s_adv_wait_timer;
static volatile bool s_adv_wait_over;
static bool s_pending_dfu;

/* GATT health gate (shared/core/od_health.h, docs/BG22_RAM_BUDGET.md section 4). The verdict
 * state is a named global so a debugger can read it. The retained record sits in .noinit behind
 * a check word, so it survives a soft reset (a fault reset) and a power-on reset reads as zero.
 * Whether the AppLoader leaves this RAM alone is unproven (docs/BG22_RAM_BUDGET.md section 4.2):
 * if it does not, the record reads as zero after every AppLoader round trip.
 *   forced     forced updater entries this power-on (bits 0-7) and the last reason (bits 8-15)
 *   exhausted  the Bluetooth stack's sl_bt_evt_system_resource_exhausted reports since power-on,
 *              saturating: heap-allocation failures (bits 0-15), buffer + message allocation
 *              failures and discarded buffers (bits 16-31)
 * Clients cannot read it (no wire field carries it in 3.0, docs/BG22_RAM_BUDGET.md section 4.5);
 * a debugger reads s_health_ret and tools/bg22_ram_dump.py decodes it. */
struct od_bg22_health_retained {
  uint32_t magic;
  uint32_t forced;
  uint32_t exhausted;
  uint32_t check;
};
#define OD_BG22_HEALTH_MAGIC 0x4F444847u
static struct od_bg22_health_retained s_health_ret __attribute__((section(".noinit")));
struct od_health od_bg22_health __attribute__((used));
/* Free heap and the memory manager's high-water mark once boot is complete, for the debugger
 * and the RAM budget (docs/BG22_RAM_BUDGET.md section 3). Volatile and used: nothing reads them
 * but a debugger, and LTO drops write-only globals. */
volatile uint32_t od_bg22_heap_free_at_boot __attribute__((used));
volatile uint32_t od_bg22_heap_hwm_at_boot __attribute__((used));
#if OD_HEALTH_UPDATE_PATTERN_SHORT_BOOTS != 0u
#if OD_HEALTH_UPDATE_PATTERN_SHORT_BOOTS <= OD_CM_GESTURE_SHORT_BOOTS || \
    (OD_FR_PATTERN_SHORT_BOOTS != 0u && OD_HEALTH_UPDATE_PATTERN_SHORT_BOOTS >= OD_FR_PATTERN_SHORT_BOOTS)
#error "the update pattern must sit strictly between the claim gesture and the factory reset"
#endif
static uint8_t s_boot_short_boots;
static bool s_boot_unclaimed;
static bool s_pattern_checked;
#endif

static uint32_t health_ret_check(void)
{
  return s_health_ret.forced ^ (s_health_ret.exhausted * 0x9E3779B1u) ^ ~OD_BG22_HEALTH_MAGIC;
}

static void health_ret_seal(void)
{
  s_health_ret.magic = OD_BG22_HEALTH_MAGIC;
  s_health_ret.check = health_ret_check();
}

/* Validates the record once per boot; an invalid one restarts from zero. Returns the forced
 * count for od_health_init(). */
static uint8_t health_retained_load(void)
{
  if (s_health_ret.magic != OD_BG22_HEALTH_MAGIC || s_health_ret.check != health_ret_check() ||
      (s_health_ret.forced & 0xFFu) > OD_HEALTH_FORCED_MAX) {
    s_health_ret.forced = 0u;
    s_health_ret.exhausted = 0u;
    health_ret_seal();
  }
  return (uint8_t)(s_health_ret.forced & 0xFFu);
}

static void health_retain(uint8_t forced, uint8_t reason)
{
  s_health_ret.forced = (uint32_t)forced | ((uint32_t)reason << 8);
  health_ret_seal();
}

static uint32_t sat_add16(uint32_t field, uint32_t n)
{
  return (field + n > 0xFFFFu || n > 0xFFFFu) ? 0xFFFFu : field + n;
}

/* Counts one stack resource-exhausted report into the retained record. */
static void health_retain_exhausted(uint32_t heap, uint32_t other)
{
  const uint32_t e = s_health_ret.exhausted;

  s_health_ret.exhausted = sat_add16(e & 0xFFFFu, heap) | (sat_add16(e >> 16, other) << 16);
  health_ret_seal();
}

/* The "proven" marker (od_health.h, SECURITY_V2 6.1): one NVM3 object holding the id of the image
 * that last served a GATT write. The id covers the version and build strings, so an update
 * starts unproven. Beside the od_hal_secret keys; a factory reset leaves it, it says nothing
 * about the owner. */
#ifndef OPENDISPLAY_BUILD_ID
#define OPENDISPLAY_BUILD_ID "bg22-dev"
#endif
#define OD_NVM3_PROVEN_KEY ((nvm3_ObjectKey_t)0x0F4420u)
static bool s_health_proven_due;

static uint32_t health_image_id(void)
{
  static const char id[] = OD_FW_VERSION "|" OPENDISPLAY_BUILD_ID;
  uint32_t h = 2166136261u;   /* FNV-1a */
  size_t i;

  for (i = 0u; i < sizeof id; i++) {
    h = (h ^ (uint8_t)id[i]) * 16777619u;
  }
  return h;
}

static bool health_proven_load(void)
{
  uint32_t stored = 0u;

  return (nvm3_defaultHandle->hasBeenOpened || nvm3_initDefault() == SL_STATUS_OK) &&
         nvm3_readData(nvm3_defaultHandle, OD_NVM3_PROVEN_KEY, &stored, sizeof stored) ==
             SL_STATUS_OK &&
         stored == health_image_id();
}

void opendisplay_ble_health_served(void)
{
  if (od_health_served(&od_bg22_health) == OD_HEALTH_CONFIRM) {
    s_health_proven_due = true;
  }
}

/* From the loop: the flash write stays out of the BGAPI event that carried the frame. */
static void health_proven_store(void)
{
  const uint32_t id = health_image_id();

  if (!s_health_proven_due) {
    return;
  }
  s_health_proven_due = false;
  if (nvm3_writeData(nvm3_defaultHandle, OD_NVM3_PROVEN_KEY, &id, sizeof id) != SL_STATUS_OK) {
    od_health_confirm_failed(&od_bg22_health);
  }
}

/* Any gatt (class 0x09) or gatt_server (class 0x0a) event means ATT traffic reached the
 * application on this link: the MTU exchange the stack requests at every connect is one. */
static bool health_is_gatt_event(uint32_t id)
{
  const uint32_t cls = (id >> 16) & 0xFFu;
  return (id & 0xFFu) == 0xA0u && (cls == 0x09u || cls == 0x0Au);
}
static bool s_pending_deep_sleep;
static uint32_t s_connection_open_ms;
static bool s_connection_timeout_close_requested;
static uint32_t s_last_batt_measure_ms;
static uint16_t s_batt_voltage_mv_cache;

static GPIO_Port_TypeDef s_od_flash_mosi_port = gpioPortA;
static uint8_t s_od_flash_mosi_pin = 0u;
static GPIO_Port_TypeDef s_od_flash_sck_port = gpioPortA;
static uint8_t s_od_flash_sck_pin = 0u;
static GPIO_Port_TypeDef s_od_flash_cs_port = gpioPortA;
static uint8_t s_od_flash_cs_pin = 0u;
static bool s_od_flash_enabled;

/* NFC / bit-bang I2C lines: initialized only from explicit NFC config packet. */
/* The DataBus instance the NFC session runs on. The pin statics below stay, because parking SCL
 * and SDA after a session is adapter policy that the transport does not own. */
static uint8_t s_od_nfc_bus_instance = 0xFFu;
static GPIO_Port_TypeDef s_od_nfc_scl_port = gpioPortA;
static uint8_t s_od_nfc_scl_pin = 0u;
static GPIO_Port_TypeDef s_od_nfc_sda_port = gpioPortA;
static uint8_t s_od_nfc_sda_pin = 0u;
static GPIO_Port_TypeDef s_od_nfc_pwr_port = gpioPortA;
static uint8_t s_od_nfc_pwr_pin = 0u;
static bool s_od_nfc_has_pwr_pin;
static bool s_od_nfc_enabled;
static uint8_t s_od_nfc_ic_type;
static uint8_t s_od_nfc_power_on_delay_ms = 40u;

typedef struct {
  bool enabled;
  uint8_t pin_cfg;
  uint8_t mode;
  bool active_high;
  uint8_t debounce_ms;
  uint8_t adv_button_byte_index;
  uint8_t adv_button_id;
  uint8_t state;
  uint32_t last_change_ms;
  int32_t int_no;
  int32_t em4_int_no;
  volatile bool irq_pending;
} od_nfc_field_detect_t;
static od_nfc_field_detect_t s_od_nfc_field_detect;
static void od_nfc_field_detect_irq_callback(uint8_t int_no, void *context);
static uint32_t s_od_nfc_field_scan_counter;
static uint8_t s_od_nfc_write_blocks[512];
static uint8_t s_od_nfc_read_data[128];
static uint8_t s_od_nfc_read_throwaway[16];

typedef struct {
  uint8_t pin_cfg;
  int8_t int_no;
  int8_t em4_int_no;
  uint8_t button_id;
  uint8_t byte_index;
  uint8_t press_count;
  bool active : 1;
  bool inverted : 1;
  bool current_state : 1;
} od_button_state_t;
_Static_assert(SL_HAL_GPIO_INTERRUPT_MAX <= INT8_MAX && SL_GPIO_INTERRUPT_UNAVAILABLE == -1,
               "button IRQ storage must fit the SDK's interrupt numbers");
static od_button_state_t s_buttons[32];
static uint8_t s_button_count;
static volatile bool s_button_msd_dirty;

static sl_status_t build_and_apply_adv(uint8_t adv_set, const char *name, bool quick);

static sl_status_t od_apply_advertising_timing(uint8_t adv_handle, uint32_t now_ms);
/* The interval last programmed is the boost one (od_apply_advertising_timing). */
static bool s_adv_timing_boosted;

#if defined(__GNUC__)
extern uint32_t __ResetReasonStart__;
#endif

typedef struct {
  uint16_t reason;
  uint16_t signature;
} od_bootloader_reset_cause_t;

#define OD_BTL_RESET_REASON_BOOTLOAD    0x0202u
#define OD_BTL_RESET_SIGNATURE_VALID    0xF00Fu

static void od_enter_gecko_bootloader(void)
{
#if defined(__GNUC__)
  uintptr_t base = (uintptr_t)&__ResetReasonStart__;
#else
  uintptr_t base = 0x20000000u;
#endif
  od_bootloader_reset_cause_t *cause = (od_bootloader_reset_cause_t *)base;
  cause->reason = OD_BTL_RESET_REASON_BOOTLOAD;
  cause->signature = OD_BTL_RESET_SIGNATURE_VALID;
  NVIC_SystemReset();
}

static bool od_advertising_api_ok(sl_status_t sc, const char *operation)
{
  if (sc == SL_STATUS_OK) {
    return true;
  }
  OD_DIAG_FATAL_SC(operation, sc);
  od_enter_gecko_bootloader();
  return false;
}

/* For a restart while no link is known. The controller may have accepted one whose opened event is
 * still queued. It holds the only connection slot, so the start is refused, but the radio is fine:
 * the event follows, and the link's closed event restarts advertising. */
static bool od_advertising_restart_ok(sl_status_t sc, const char *operation)
{
  return sc == SL_STATUS_BT_CTRL_CONNECTION_LIMIT_EXCEEDED || od_advertising_api_ok(sc, operation);
}

static bool od_pin_decode(uint8_t v, GPIO_Port_TypeDef *port_out, uint8_t *pin_out)
{
  if (v == GPIO_PIN_UNUSED) {
    return false;
  }
  unsigned pr = (unsigned)(v >> 4) & 0x0Fu;
  unsigned pn = (unsigned)(v & 0x0Fu);
  if (pr > (unsigned)GPIO_PORT_MAX || pn > 15u) {
    return false;
  }
  *port_out = (GPIO_Port_TypeDef)(gpioPortA + pr);
  *pin_out = (uint8_t)pn;
  return true;
}

static uint8_t od_read_button_pin(uint8_t pin_cfg)
{
  GPIO_Port_TypeDef port;
  uint8_t pin;
  if (!od_pin_decode(pin_cfg, &port, &pin)) {
    return 0u;
  }
  return (uint8_t)(GPIO_PinInGet(port, pin) != 0);
}

static void od_setup_button_pin(uint8_t pin_cfg, bool pullup, bool pulldown)
{
  GPIO_Port_TypeDef port;
  uint8_t pin;
  if (!od_pin_decode(pin_cfg, &port, &pin)) {
    return;
  }
  if (pullup) {
    GPIO_PinModeSet(port, pin, gpioModeInputPull, 1);
  } else if (pulldown) {
    GPIO_PinModeSet(port, pin, gpioModeInputPull, 0);
  } else {
    GPIO_PinModeSet(port, pin, gpioModeInput, 0);
  }
}

static void od_button_irq_callback(uint8_t int_no, void *context)
{
  od_button_state_t *st = (od_button_state_t *)context;
  uint8_t pin_state;
  uint8_t logical_state;
  uint8_t encoded;

  (void)int_no;
  if (st == NULL || !st->active) {
    return;
  }
  pin_state = od_read_button_pin(st->pin_cfg);
  logical_state = (st->inverted ? (pin_state == 0u) : (pin_state != 0u)) ? 1u : 0u;
  if (logical_state == st->current_state) {
    return;
  }
  st->current_state = logical_state;
  if (logical_state != 0u) {
    st->press_count = (uint8_t)((st->press_count + 1u) & PRESS_COUNT_MASK);
  }
  encoded = (uint8_t)((st->button_id & BUTTON_ID_MASK)
            | ((st->press_count & PRESS_COUNT_MASK) << PRESS_COUNT_SHIFT)
            | ((st->current_state & 0x01u) << BUTTON_STATE_SHIFT));
  dynamic_return[st->byte_index] = encoded;
  s_button_msd_dirty = true;
  /* Press edge only. A release is a separate trigger the table can ask for, and
   * firing both on one entry would run every button action twice. Not in claim mode, which
   * runs none of the device's own content and reads the buttons itself (SECURITY_V2 7.11). */
  if (logical_state != 0u && !od_claim_mode_active()) {
    od_action_trigger(OD_TRIG_BUTTON_PRESS, (uint16_t)(1u << st->button_id));
  }
  app_proceed();
}

static void od_buttons_deinit_interrupts(void)
{
  uint8_t i;
  for (i = 0u; i < s_button_count; i++) {
    od_button_state_t *st = &s_buttons[i];
    if (st->active && st->int_no >= 0) {
      (void)sl_gpio_deconfigure_external_interrupt(st->int_no);
      st->int_no = -1;
    }
    if (st->active && st->em4_int_no >= 0) {
      (void)sl_gpio_deconfigure_wakeup_em4_interrupt(st->em4_int_no);
      st->em4_int_no = -1;
    }
  }
}

static void od_buttons_init_from_config(void)
{
  const struct GlobalConfig *cfg = &s_od_global_config;
  uint8_t i;
  uint8_t bi;

  od_buttons_deinit_interrupts();
  s_button_count = 0u;
  s_button_msd_dirty = false;
  memset(s_buttons, 0, sizeof(s_buttons));
  OD_DIAG("[OD][BTN] init: binary_input_count=%u\r\n", (unsigned)cfg->binary_input_count);
  for (i = 0; i < cfg->binary_input_count; i++) {
    const struct BinaryInputs *input = &cfg->binary_inputs[i];
    const uint8_t local_pins[8] = {
      input->input_pin_1, input->input_pin_2, input->input_pin_3, input->input_pin_4,
      input->input_pin_5, input->input_pin_6, input->input_pin_7, input->input_pin_8
    };
    if (input->input_type != 1u || input->button_data_byte_index >= sizeof(dynamic_return)) {
      OD_DIAG("[OD][BTN] skip instance=%u input_type=%u byte_index=%u\r\n",
             (unsigned)input->instance_number,
             (unsigned)input->input_type,
             (unsigned)input->button_data_byte_index);
      continue;
    }
    OD_DIAG("[OD][BTN] instance=%u byte_index=%u invert=0x%02X pullup=0x%02X pulldown=0x%02X\r\n",
           (unsigned)input->instance_number,
           (unsigned)input->button_data_byte_index,
           (unsigned)input->invert,
           (unsigned)input->pullups,
           (unsigned)input->pulldowns);
    for (bi = 0u; bi < 8u && s_button_count < (uint8_t)(sizeof(s_buttons) / sizeof(s_buttons[0])); bi++) {
      od_button_state_t *st;
      bool pullup;
      bool pulldown;
      bool pressed;
      uint8_t pin_state_raw;
      uint8_t pin_cfg = local_pins[bi];
      bool pin_used = (input->pins_used & (uint8_t)(1u << bi)) != 0u;
      if (!pin_used) {
        continue;
      }
      if (pin_cfg == GPIO_PIN_UNUSED) {
        OD_DIAG("[OD][BTN] skip used slot=%u pin=0xFF (not configured)\r\n", (unsigned)bi);
        continue;
      }
      st = &s_buttons[s_button_count];
      pullup = (input->pullups & (uint8_t)(1u << bi)) != 0u;
      pulldown = (input->pulldowns & (uint8_t)(1u << bi)) != 0u;
      od_setup_button_pin(pin_cfg, pullup, pulldown);
      st->active = true;
      st->pin_cfg = pin_cfg;
      st->button_id = (uint8_t)(((input->instance_number * 8u) + bi) & BUTTON_ID_MASK);
      st->byte_index = input->button_data_byte_index;
      st->inverted = (input->invert & (uint8_t)(1u << bi)) != 0u;
      st->int_no = -1;
      st->em4_int_no = -1;
      pin_state_raw = od_read_button_pin(pin_cfg);
      pressed = st->inverted ? (pin_state_raw == 0u) : (pin_state_raw != 0u);
      st->current_state = pressed ? 1u : 0u;
      dynamic_return[st->byte_index] =
        (uint8_t)((st->button_id & BUTTON_ID_MASK) | ((st->current_state & 0x01u) << BUTTON_STATE_SHIFT));
      OD_DIAG("[OD][BTN] arm idx=%u slot=%u pin=0x%02X button_id=%u pin_state=%s init_state=%u\r\n",
             (unsigned)s_button_count,
             (unsigned)bi,
             (unsigned)pin_cfg,
             (unsigned)st->button_id,
             pin_state_raw ? "HIGH" : "LOW",
             (unsigned)st->current_state);
      {
        sl_gpio_t gpio = {
          .port = (sl_gpio_port_t)(pin_cfg >> 4),
          .pin = (pin_cfg & 0x0Fu)
        };
        int32_t int_no = -1;
        if (sl_gpio_configure_external_interrupt(&gpio,
                                                 &int_no,
                                                 SL_GPIO_INTERRUPT_RISING_FALLING_EDGE,
                                                 od_button_irq_callback,
                                                 st) == SL_STATUS_OK) {
          st->int_no = (int8_t)int_no;
          OD_DIAG("[OD][BTN] irq ok idx=%u int_no=%ld\r\n",
                 (unsigned)s_button_count, (long)st->int_no);
        } else {
          OD_DIAG("[OD][BTN] irq fail idx=%u pin=0x%02X\r\n",
                 (unsigned)s_button_count, (unsigned)pin_cfg);
        }
      }
      s_button_count++;
    }
  }
  OD_DIAG("[OD][BTN] init done active_buttons=%u\r\n", (unsigned)s_button_count);
}

/* SECURITY_V2 7.11: the buttons od_buttons_init_from_config() registers from the config in
 * use, by the same rules, without any the config flags as a power-off button. */
uint8_t od_claim_app_buttons(struct od_hold_button *out, uint8_t cap)
{
  const struct GlobalConfig *cfg = &s_od_global_config;
  uint8_t registered = 0u;
  uint8_t n = 0u;
  uint8_t i;
  uint8_t bi;

  for (i = 0u; i < cfg->binary_input_count; i++) {
    const struct BinaryInputs *input = &cfg->binary_inputs[i];
    const uint8_t local_pins[8] = {
      input->input_pin_1, input->input_pin_2, input->input_pin_3, input->input_pin_4,
      input->input_pin_5, input->input_pin_6, input->input_pin_7, input->input_pin_8
    };

    if (input->input_type != 1u || input->button_data_byte_index >= sizeof(dynamic_return)) {
      continue;
    }
    for (bi = 0u; bi < 8u && registered < (uint8_t)(sizeof(s_buttons) / sizeof(s_buttons[0])); bi++) {
      const uint8_t bit = (uint8_t)(1u << bi);

      if ((input->pins_used & bit) == 0u || local_pins[bi] == GPIO_PIN_UNUSED) {
        continue;
      }
      registered++;
      if ((input->power_off_flags & bit) != 0u) {
        continue;
      }
      if (n >= cap) {
        return n;
      }
      out[n].pin = local_pins[bi];
      out[n].flags = (uint8_t)(((input->invert & bit) != 0u ? OD_HOLD_BTN_ACTIVE_LOW : 0u) |
                               ((input->pullups & bit) != 0u ? OD_HOLD_BTN_PULL_UP : 0u) |
                               ((input->pulldowns & bit) != 0u ? OD_HOLD_BTN_PULL_DOWN : 0u));
      n++;
    }
  }
  return n;
}

/* The refresh itself blocks the loop, which the hold sees as a gap in its samples. */
bool od_claim_app_hold_blank(void)
{
  return od_xfer_active() || opendisplay_led_running();
}

static const struct od_bc_controller *s_claim_reservation;

bool opendisplay_ble_claim_reserved(void)
{
    return s_claim_reservation != NULL;
}

bool od_claim_app_teardown_pending(void)
{
  return s_config_changed || od_bg22_teardown_pending(s_pending_dfu, s_pending_deep_sleep,
                                  s_connection_timeout_close_requested);
}

bool od_claim_app_update_hold(bool acquire)
{
  /* DFU is scheduled and executed by this same superloop. */
  return !acquire || !s_pending_dfu;
}

void od_claim_app_reserve(const struct od_bc_controller *controller)
{
  s_claim_reservation = controller;
}

bool od_claim_app_reserved(const struct od_bc_controller *controller)
{
  return s_claim_reservation == controller;
}

void od_claim_app_rebase(uint32_t instance, uint64_t released)
{
  if (od_claim_app_link_id(true) == instance) {
    s_connection_open_ms = (uint32_t)released;
  }
}

uint32_t od_claim_app_link_id(bool verify)
{
  uint8_t security_mode, key_size, bonding;

  if (g_connection == 0xFFu) {
    return 0u;
  }
  /* sl_bt_step has run the stack, but a close event can still be behind other events. */
  if (verify && sl_bt_connection_get_security_status(g_connection, &security_mode, &key_size,
                                                      &bonding) != SL_STATUS_OK) {
    return 0u;
  }
  return opendisplay_pipe_connection_tag();
}


static void od_publish_button_msd(uint8_t adv_handle, uint32_t now_ms)
{
  if (!s_button_msd_dirty || adv_handle == 0xFFu || g_connection != 0xFFu || s_adv_paused) {
    return;
  }
  s_button_msd_dirty = false;
  od_adv_app_boost();
  (void)sl_bt_advertiser_stop(adv_handle);
  if (!od_advertising_api_ok(build_and_apply_adv(adv_handle, s_dev_name, true),
                             "button advertising data update") ||
      !od_advertising_api_ok(od_apply_advertising_timing(adv_handle, now_ms),
                             "button advertising timing") ||
      !od_advertising_restart_ok(sl_bt_legacy_advertiser_start(
                                     adv_handle, sl_bt_legacy_advertiser_connectable),
                                 "button advertising restart")) {
    return;
  }
}

static void od_buttons_arm_em4_wakeup(void)
{
  uint8_t i;
  for (i = 0u; i < s_button_count; i++) {
    od_button_state_t *st = &s_buttons[i];
    sl_gpio_t gpio;
    int32_t em4_int_no = SL_GPIO_INTERRUPT_UNAVAILABLE;
    sl_status_t sc;
    bool wake_polarity_high;

    if (!st->active) {
      continue;
    }
    gpio.port = (sl_gpio_port_t)(st->pin_cfg >> 4);
    gpio.pin = (st->pin_cfg & 0x0Fu);
    wake_polarity_high = !st->inverted;
    sc = sl_gpio_configure_wakeup_em4_interrupt(&gpio,
                                                &em4_int_no,
                                                wake_polarity_high,
                                                od_button_irq_callback,
                                                st);
    if (sc == SL_STATUS_OK) {
      st->em4_int_no = (int8_t)em4_int_no;
      OD_DIAG("[OD][BTN] EM4 wake armed pin=0x%02X em4_int=%ld polarity=%s\r\n",
             (unsigned)st->pin_cfg,
             (long)em4_int_no,
             wake_polarity_high ? "high" : "low");
    } else {
      OD_DIAG("[OD][BTN] EM4 wake arm failed pin=0x%02X sc=0x%04lX\r\n",
             (unsigned)st->pin_cfg, (unsigned long)sc);
    }
  }
}

static bool od_nfc_type3_paged_block_read16(uint8_t bus_id, uint8_t dev7, uint8_t sub,
                                            uint8_t *out16)
{
  if (out16 == NULL) {
    return false;
  }
  /* START, addr|W, sub, REPEATED START, addr|R, 16 bytes with the last NACKed -- one
   * transaction, which is what write_read means. */
  return od_hal_i2c_write_read(bus_id, dev7, &sub, 1u, out16, 16u) == OD_HAL_I2C_OK;
}

#if OD_TNB132M_BOOT_PROBE

/* Type-3 NDEF read: 0x48 sub=0 returns the NFC Forum Attribute Information
 * (Ver|Nbr|Nbw|Nmaxb|rsv[4]|WriteFlag|RWFlag|Ln[3]|Sum[2]); NDEF data blocks are
 * byte-offset reads at dev=0x40 (sub=0x10 for blk1, 0x20 for blk2, ..). TNB132M
 * caches only AI + Nbr data blocks (Nbr=2 here) per anchor, so re-anchor via
 * 0x48 sub=0 before each data read so block 3+ still lands in the cache window.
 * Decodes the first record's TNF/type/payload so RTT matches phone output. */
static void od_nfc_boot_dump_ndef_t3(GPIO_Port_TypeDef scl_port, uint8_t scl_pin,
                                     GPIO_Port_TypeDef sda_port, uint8_t sda_pin)
{
  uint8_t ai[16];
  uint8_t data[64];
  uint32_t ln;
  uint16_t sum_calc, sum_read;
  unsigned need_blocks;

  if (!od_nfc_type3_paged_block_read16(bus_id, 0x48u, 0x00u, ai)) {
    OD_DIAG("[OD] NFC ndef AI @0x48 sub=0: NACK\r\n");
    return;
  }
  if (ai[0] != 0x10u) {
    OD_DIAG("[OD] NFC ndef AI ver=%02x (not 1.x) — skip decode\r\n", ai[0]);
    return;
  }
  ln = ((uint32_t)ai[11] << 16) | ((uint32_t)ai[12] << 8) | (uint32_t)ai[13];
  sum_read = (uint16_t)(((uint16_t)ai[14] << 8) | (uint16_t)ai[15]);
  sum_calc = 0;
  for (unsigned i = 0; i < 14u; i++) {
    sum_calc = (uint16_t)(sum_calc + ai[i]);
  }
  OD_DIAG("[OD] NFC ndef AI Ver=%u.%u Nbr=%u Nbw=%u Nmaxb=%u RWFlag=%02x Ln=%lu Sum=%04x (calc %04x %s)\r\n",
         (unsigned)(ai[0] >> 4), (unsigned)(ai[0] & 0x0Fu), (unsigned)ai[1], (unsigned)ai[2],
         (unsigned)(((uint16_t)ai[3] << 8) | ai[4]), ai[10], (unsigned long)ln, (unsigned)sum_read,
         (unsigned)sum_calc, sum_calc == sum_read ? "OK" : "BAD");
  if (ln == 0u || ln > sizeof(data)) {
    OD_DIAG("[OD] NFC ndef Ln=%lu out of range (max %u)\r\n",
           (unsigned long)ln, (unsigned)sizeof(data));
    return;
  }
  need_blocks = (unsigned)((ln + 15u) / 16u);
  for (unsigned b = 0; b < need_blocks; b++) {
    uint8_t byte_off = (uint8_t)(0x10u + b * 0x10u);
    uint8_t throwaway[16];
    (void)od_nfc_type3_paged_block_read16(bus_id, 0x48u, 0x00u,
                                          throwaway);
    sl_udelay_wait(500);
    if (!od_nfc_type3_paged_block_read16(bus_id, 0x40u,
                                         byte_off, &data[b * 16u])) {
      OD_DIAG("[OD] NFC ndef blk%u @0x40 sub=%02x: NACK\r\n", b + 1u, (unsigned)byte_off);
      return;
    }
    OD_DIAG("[OD] NFC ndef blk%u %04x:", b + 1u, b * 16u);
    for (unsigned j = 0; j < 16u; j++) {
      OD_DIAG(" %02x", data[b * 16u + j]);
    }
    OD_DIAG("\r\n");
    sl_udelay_wait(200);
  }
  {
    uint8_t tnf0 = data[0] & 0x07u;
    if (ln < 4u || tnf0 == 0u || tnf0 >= 6u) {
      OD_DIAG("[OD] NFC ndef record too short or bad TNF (ln=%lu hdr=%02x tnf=%u)\r\n",
             (unsigned long)ln, data[0], tnf0);
      return;
    }
  }
  {
    uint8_t hdr = data[0];
    uint8_t tnf = hdr & 0x07u;
    bool sr = (hdr & 0x10u) != 0;
    bool il = (hdr & 0x08u) != 0;
    unsigned tlen = data[1];
    unsigned plen;
    unsigned off;
    unsigned ilen = 0;
    if (sr) {
      plen = data[2];
      off = 3u;
    } else {
      if (ln < 6u) {
        OD_DIAG("[OD] NFC ndef long-format truncated\r\n");
        return;
      }
      plen = ((unsigned)data[2] << 24) | ((unsigned)data[3] << 16) | ((unsigned)data[4] << 8) | data[5];
      off = 6u;
    }
    if (il) {
      if (ln < off + 1u) {
        OD_DIAG("[OD] NFC ndef IL truncated\r\n");
        return;
      }
      ilen = data[off];
      off += 1u;
    }
    if (off + tlen + ilen + plen > ln) {
      OD_DIAG("[OD] NFC ndef fields exceed Ln (off=%u tlen=%u il=%u plen=%u ln=%lu)\r\n",
             off, tlen, ilen, plen, (unsigned long)ln);
      return;
    }
    OD_DIAG("[OD] NFC ndef rec TNF=%u SR=%u IL=%u tlen=%u plen=%u type=\"%.*s\"\r\n",
           tnf, (unsigned)sr, (unsigned)il, tlen, plen, tlen, (const char *)&data[off]);
    off += tlen + ilen;
    if (tnf == 0x01u && tlen == 1u && data[off - tlen - ilen] == 'T' && plen >= 1u) {
      unsigned stat = data[off];
      unsigned lang_len = stat & 0x3Fu;
      if (1u + lang_len <= plen) {
        OD_DIAG("[OD] NFC ndef Text lang=\"%.*s\" utf%u text=\"%.*s\"\r\n",
               lang_len, (const char *)&data[off + 1u], (stat & 0x80u) ? 16u : 8u,
               (unsigned)(plen - 1u - lang_len), (const char *)&data[off + 1u + lang_len]);
      }
    }
  }
}

#endif /* OD_TNB132M_BOOT_PROBE */

/* Type-3 16-byte block write: START, dev+W, sub, 16 data bytes, STOP. Mirrors the
 * paged read on the write side — AI goes to dev=0x48 sub=0, NDEF data blocks go to
 * dev=0x40 sub=0x10/0x20/... (same byte-offset mapping as the read path). */
static bool od_nfc_type3_paged_block_write16(uint8_t bus_id, uint8_t dev7, uint8_t sub,
                                             const uint8_t *in16)
{
  /* Bounded local, not a heap allocation: sub plus one 16-byte block, on a 32 KB part. */
  uint8_t buf[1u + 16u];

  if (in16 == NULL) {
    return false;
  }
  buf[0] = sub;
  for (uint8_t i = 0; i < 16u; i++) {
    buf[1u + i] = in16[i];
  }
  return od_hal_i2c_write(bus_id, dev7, buf, (uint16_t)sizeof buf) == OD_HAL_I2C_OK;
}

#if OD_TNB132M_BOOT_PROBE
#if OD_TNB132M_WRITE_NDEF
/* Replace the NDEF with a UTF-8 Text record (lang="en"). Max 25 chars so the whole
 * record fits in AI + 2 data blocks (TNB132M Nbr=2 cache limit). Reads the current
 * AI first to preserve RWFlag so the NFC Forum read/write bit keeps its factory
 * value — we only modify Ln and checksum. */
static bool od_nfc_write_ndef_text_en(GPIO_Port_TypeDef scl_port, uint8_t scl_pin,
                                      GPIO_Port_TypeDef sda_port, uint8_t sda_pin,
                                      const char *text)
{
  uint8_t ai[16] = { 0 };
  uint8_t blocks[32] = { 0 };
  uint8_t cur_ai[16];
  size_t tlen = (text != NULL) ? strlen(text) : 0u;
  unsigned plen;
  unsigned recln;
  uint16_t sum;
  unsigned i;
  unsigned need_blocks;

  if (tlen == 0u || tlen > 25u) {
    OD_DIAG("[OD] NFC write: text len %u out of range (1..25)\r\n", (unsigned)tlen);
    return false;
  }
  plen = 1u + 2u + (unsigned)tlen;
  recln = 4u + plen;

  blocks[0] = 0xD1u;
  blocks[1] = 0x01u;
  blocks[2] = (uint8_t)plen;
  blocks[3] = 0x54u;
  blocks[4] = 0x02u;
  blocks[5] = (uint8_t)'e';
  blocks[6] = (uint8_t)'n';
  for (i = 0; i < tlen; i++) {
    blocks[7u + i] = (uint8_t)text[i];
  }

  ai[0] = 0x10u;
  ai[1] = 0x02u;
  ai[2] = 0x01u;
  ai[3] = 0x00u;
  ai[4] = 0x3Cu;
  ai[11] = (uint8_t)((recln >> 16) & 0xFFu);
  ai[12] = (uint8_t)((recln >> 8) & 0xFFu);
  ai[13] = (uint8_t)(recln & 0xFFu);
  if (od_nfc_type3_paged_block_read16(bus_id, 0x48u, 0x00u, cur_ai)
      && cur_ai[0] == 0x10u) {
    ai[10] = cur_ai[10];
  }
  sum = 0;
  for (i = 0; i < 14u; i++) {
    sum = (uint16_t)(sum + ai[i]);
  }
  ai[14] = (uint8_t)(sum >> 8);
  ai[15] = (uint8_t)(sum & 0xFFu);

  need_blocks = (recln + 15u) / 16u;
  OD_DIAG("[OD] NFC write: Ln=%u RWFlag=%02x text=\"%s\" (%u blk)\r\n",
         recln, ai[10], text, need_blocks);
  if (!od_nfc_type3_paged_block_write16(bus_id, 0x48u, 0x00u, ai)) {
    OD_DIAG("[OD] NFC write: AI @0x48 sub=0 NACK\r\n");
    return false;
  }
  sl_udelay_wait(10000);
  for (i = 0; i < need_blocks; i++) {
    uint8_t byte_off = (uint8_t)(0x10u + i * 0x10u);
    if (!od_nfc_type3_paged_block_write16(bus_id, 0x40u, byte_off,
                                          &blocks[i * 16u])) {
      OD_DIAG("[OD] NFC write: blk%u @0x40 sub=%02x NACK\r\n", i + 1u, (unsigned)byte_off);
      return false;
    }
    sl_udelay_wait(10000);
  }
  OD_DIAG("[OD] NFC write: OK\r\n");
  return true;
}
#endif /* OD_TNB132M_WRITE_NDEF */
#endif /* OD_TNB132M_BOOT_PROBE */

/* Wake TNB132M host I2C + open the byte-offset Type-3 data window at 0x40.
 * After EEPROM/block writes via 0x48/0x40, callers must run this again or
 * 0x48 sub=0 still returns updated AI while 0x40 sub=0x10 reads all 0xFF (RF /
 * tag RAM cache repopulates; MCU window must be re-opened). */
static void od_nfc_tnb132m_prime_type3(uint8_t bus_id)
{
  static const uint8_t open_window[2] = { 0x21u, 0x04u };
  static const uint8_t sel_25[1]      = { 0x25u };
  static const uint8_t sel_30[1]      = { 0x30u };
  uint8_t sink1;
  uint8_t sink16[16];

  /* Results are deliberately discarded, as they always were: these are wake/window pokes whose
   * ACKs the deployed sequence never checked, and starting to check them here would be a
   * behaviour change. */
  (void)od_hal_i2c_write(bus_id, 0x30u, open_window, (uint16_t)sizeof open_window);
  (void)od_hal_i2c_write_read(bus_id, 0x30u, sel_25, 1u, &sink1, 1u);

  sl_udelay_wait(20000);

  (void)od_hal_i2c_write_read(bus_id, 0x43u, sel_30, 1u, sink16, (uint16_t)sizeof sink16);
}

static void od_nfc_field_detect_init_from_config(const struct NfcConfig *nfc_cfg)
{
  memset(&s_od_nfc_field_detect, 0, sizeof(s_od_nfc_field_detect));
  s_od_nfc_field_detect.int_no = -1;
  s_od_nfc_field_detect.em4_int_no = -1;
  s_od_nfc_field_scan_counter = 0u;
  if (nfc_cfg == NULL) {
    return;
  }
  if (nfc_cfg->field_detect_mode == 0u || nfc_cfg->field_detect_pin == GPIO_PIN_UNUSED) {
    return;
  }
  s_od_nfc_field_detect.enabled = true;
  s_od_nfc_field_detect.pin_cfg = nfc_cfg->field_detect_pin;
  s_od_nfc_field_detect.mode = nfc_cfg->field_detect_mode;
  s_od_nfc_field_detect.active_high = (nfc_cfg->field_detect_active != 0u);
  s_od_nfc_field_detect.debounce_ms = nfc_cfg->field_detect_debounce_ms;
  s_od_nfc_field_detect.adv_button_byte_index = nfc_cfg->adv_button_byte_index;
  s_od_nfc_field_detect.adv_button_id = (uint8_t)(nfc_cfg->adv_button_button_id & BUTTON_ID_MASK);
  od_setup_button_pin(s_od_nfc_field_detect.pin_cfg, false, false);
  if (s_od_nfc_field_detect.mode == 2u) {
    sl_gpio_t gpio = {
      .port = (sl_gpio_port_t)(s_od_nfc_field_detect.pin_cfg >> 4),
      .pin = (s_od_nfc_field_detect.pin_cfg & 0x0Fu)
    };
    if (sl_gpio_configure_external_interrupt(&gpio,
                                             &s_od_nfc_field_detect.int_no,
                                             SL_GPIO_INTERRUPT_RISING_FALLING_EDGE,
                                             od_nfc_field_detect_irq_callback,
                                             &s_od_nfc_field_detect) == SL_STATUS_OK) {
      OD_DIAG("[OD][NFC] field-detect IRQ enabled int_no=%ld\r\n", (long)s_od_nfc_field_detect.int_no);
    } else {
      s_od_nfc_field_detect.int_no = -1;
      OD_DIAG("[OD][NFC] field-detect IRQ setup failed; falling back to polling\r\n");
    }
  }
  {
    uint8_t pin_state = od_read_button_pin(s_od_nfc_field_detect.pin_cfg);
    uint8_t logical = (s_od_nfc_field_detect.active_high ? (pin_state != 0u) : (pin_state == 0u)) ? 1u : 0u;
    /* Start from 0 so the first post-init sample can create a 0->1 scan edge. */
    s_od_nfc_field_detect.state = 0u;
    if (s_od_nfc_field_detect.adv_button_byte_index < sizeof(dynamic_return)) {
      dynamic_return[s_od_nfc_field_detect.adv_button_byte_index] =
        (uint8_t)((s_od_nfc_field_detect.state & 0x01u)
                  | (((s_od_nfc_field_scan_counter & 0x7Fu) << 1) & 0xFEu));
    }
    (void)logical;
  }
  OD_DIAG("[OD][NFC] field-detect pin=0x%02X state=%u byte_index=%u button_id=%u\r\n",
         (unsigned)s_od_nfc_field_detect.pin_cfg,
         (unsigned)s_od_nfc_field_detect.state,
         (unsigned)s_od_nfc_field_detect.adv_button_byte_index,
         (unsigned)s_od_nfc_field_detect.adv_button_id);
}

static bool od_nfc_field_detect_refresh(uint32_t now_ms, bool force_log)
{
  uint8_t pin_state;
  uint8_t logical;
  uint8_t prev_state;
  bool scan_event = false;

  if (!s_od_nfc_field_detect.enabled) {
    return false;
  }
  if (s_od_nfc_field_detect.adv_button_byte_index >= sizeof(dynamic_return)) {
    return false;
  }

  pin_state = od_read_button_pin(s_od_nfc_field_detect.pin_cfg);
  logical = (s_od_nfc_field_detect.active_high ? (pin_state != 0u) : (pin_state == 0u)) ? 1u : 0u;
  prev_state = s_od_nfc_field_detect.state;

  if (!force_log && logical == prev_state) {
    return false;
  }
  if (!force_log
      && s_od_nfc_field_detect.debounce_ms != 0u
      && (now_ms - s_od_nfc_field_detect.last_change_ms) < s_od_nfc_field_detect.debounce_ms) {
    return false;
  }

  s_od_nfc_field_detect.last_change_ms = now_ms;
  s_od_nfc_field_detect.state = logical;
  if (logical != 0u && prev_state == 0u) {
    s_od_nfc_field_scan_counter = (uint32_t)((s_od_nfc_field_scan_counter + 1u) & 0x7Fu);
    scan_event = true;
    od_action_trigger(OD_TRIG_NFC_FIELD, 0u);
  }
  dynamic_return[s_od_nfc_field_detect.adv_button_byte_index] =
    (uint8_t)((logical & 0x01u)
              | (((s_od_nfc_field_scan_counter & 0x7Fu) << 1) & 0xFEu));

  if (force_log) {
    OD_DIAG("[OD][NFC] field-detect sample pin=0x%02X raw=%u state=%u ctr7=%lu adv=0x%02X (active_%s)\r\n",
           (unsigned)s_od_nfc_field_detect.pin_cfg,
           (unsigned)pin_state,
           (unsigned)logical,
           (unsigned long)s_od_nfc_field_scan_counter,
           (unsigned)dynamic_return[s_od_nfc_field_detect.adv_button_byte_index],
           s_od_nfc_field_detect.active_high ? "high" : "low");
  } else {
    OD_DIAG("[OD][NFC] field-detect pin=0x%02X raw=%u state %u->%u ctr7=%lu adv=0x%02X%s (active_%s)\r\n",
           (unsigned)s_od_nfc_field_detect.pin_cfg,
           (unsigned)pin_state,
           (unsigned)prev_state,
           (unsigned)logical,
           (unsigned long)s_od_nfc_field_scan_counter,
           (unsigned)dynamic_return[s_od_nfc_field_detect.adv_button_byte_index],
           scan_event ? " scan++" : "",
           s_od_nfc_field_detect.active_high ? "high" : "low");
  }
  return true;
}

static void od_nfc_field_detect_irq_callback(uint8_t int_no, void *context)
{
  od_nfc_field_detect_t *st = (od_nfc_field_detect_t *)context;
  (void)int_no;
  if (st == NULL || !st->enabled) {
    return;
  }
  st->irq_pending = true;
}

static void od_nfc_field_detect_arm_em4_wakeup(void)
{
  sl_gpio_t gpio;
  sl_status_t sc;
  int32_t em4_int_no = SL_GPIO_INTERRUPT_UNAVAILABLE;

  if (!s_od_nfc_field_detect.enabled) {
    return;
  }

  gpio.port = (sl_gpio_port_t)(s_od_nfc_field_detect.pin_cfg >> 4);
  gpio.pin = (s_od_nfc_field_detect.pin_cfg & 0x0Fu);
  sc = sl_gpio_configure_wakeup_em4_interrupt(&gpio,
                                              &em4_int_no,
                                              s_od_nfc_field_detect.active_high,
                                              od_nfc_field_detect_irq_callback,
                                              &s_od_nfc_field_detect);
  if (sc == SL_STATUS_OK) {
    s_od_nfc_field_detect.em4_int_no = em4_int_no;
    OD_DIAG("[OD][NFC] EM4 wake armed on field-detect pin=0x%02X em4_int=%ld polarity=%s\r\n",
           (unsigned)s_od_nfc_field_detect.pin_cfg,
           (long)em4_int_no,
           s_od_nfc_field_detect.active_high ? "high" : "low");
  } else {
    OD_DIAG("[OD][NFC] EM4 wake arm failed pin=0x%02X sc=0x%04lX\r\n",
           (unsigned)s_od_nfc_field_detect.pin_cfg, (unsigned long)sc);
  }
}

static bool od_nfc_field_detect_process(uint32_t now_ms)
{
  if (!s_od_nfc_field_detect.enabled) {
    return false;
  }
  if (s_od_nfc_field_detect.mode == 2u) {
    if (!s_od_nfc_field_detect.irq_pending) {
      return false;
    }
    s_od_nfc_field_detect.irq_pending = false;
    return od_nfc_field_detect_refresh(now_ms, false);
  }
  return od_nfc_field_detect_refresh(now_ms, false);
}

static void od_nfc_autoinit_from_config(const struct GlobalConfig *cfg)
{
  const struct NfcConfig *nfc_cfg = NULL;
  const struct DataBus *bus = NULL;
  uint8_t i;
  GPIO_Port_TypeDef pwr_port;
  uint8_t pwr_pin;

  s_od_nfc_enabled = false;
  s_od_nfc_has_pwr_pin = false;
  s_od_nfc_ic_type = OD_NFC_IC_AUTO;
  s_od_nfc_power_on_delay_ms = 40u;
  memset(&s_od_nfc_field_detect, 0, sizeof(s_od_nfc_field_detect));
  s_od_nfc_field_detect.int_no = -1;

  if (cfg == NULL || !cfg->loaded || cfg->nfc_config_count == 0u) {
    OD_DIAG("[OD][NFC] no NFC config packet (0x2A); NFC init disabled\r\n");
    return;
  }

  for (i = 0u; i < cfg->nfc_config_count; i++) {
    if ((cfg->nfc_configs[i].flags & 0x01u) != 0u) {
      nfc_cfg = &cfg->nfc_configs[i];
      break;
    }
  }
  if (nfc_cfg == NULL) {
    OD_DIAG("[OD][NFC] NFC configs present, but none enabled; NFC init disabled\r\n");
    return;
  }

  /* The shared resolver rather than a local scan: this one already keyed on instance_number and
   * was the correct site, but it stopped at the first duplicate and had no bound against a
   * corrupted data_bus_count. One policy, so "declared twice" means no bus everywhere rather than
   * an arbitrary one here. */
  bus = od_config_data_bus(cfg, nfc_cfg->bus_instance);
  s_od_nfc_bus_instance = nfc_cfg->bus_instance;
  if (bus == NULL || bus->bus_type != OD_BUS_TYPE_I2C) {
    OD_DIAG("[OD][NFC] bus instance=%u missing/non-I2C; NFC init disabled\r\n", (unsigned)nfc_cfg->bus_instance);
    return;
  }
  if (!od_pin_decode(bus->pin_1, &s_od_nfc_scl_port, &s_od_nfc_scl_pin)
      || !od_pin_decode(bus->pin_2, &s_od_nfc_sda_port, &s_od_nfc_sda_pin)) {
    OD_DIAG("[OD][NFC] bad bus pins for instance=%u; NFC init disabled\r\n", (unsigned)nfc_cfg->bus_instance);
    return;
  }

  s_od_nfc_ic_type = nfc_cfg->nfc_ic_type;
  s_od_nfc_power_on_delay_ms = (nfc_cfg->power_on_delay_ms == 0u) ? 40u : nfc_cfg->power_on_delay_ms;

  if (nfc_cfg->power_pin != GPIO_PIN_UNUSED && od_pin_decode(nfc_cfg->power_pin, &pwr_port, &pwr_pin)) {
    s_od_nfc_has_pwr_pin = true;
    s_od_nfc_pwr_port = pwr_port;
    s_od_nfc_pwr_pin = pwr_pin;
  } else if (od_pin_decode(bus->pin_3, &pwr_port, &pwr_pin)) {
    s_od_nfc_has_pwr_pin = true;
    s_od_nfc_pwr_port = pwr_port;
    s_od_nfc_pwr_pin = pwr_pin;
  }

  if (s_od_nfc_ic_type != OD_NFC_IC_AUTO && s_od_nfc_ic_type != OD_NFC_IC_TNB132M) {
    OD_DIAG("[OD][NFC] ic_type=%u unsupported yet; NFC init disabled\r\n", (unsigned)s_od_nfc_ic_type);
    return;
  }
  s_od_nfc_enabled = true;
  od_nfc_field_detect_init_from_config(nfc_cfg);
  OD_DIAG("[OD][NFC] enabled: bus=%u ic_type=%u scl=0x%02X sda=0x%02X pwr=%s\r\n",
         (unsigned)nfc_cfg->bus_instance,
         (unsigned)s_od_nfc_ic_type,
         (unsigned)bus->pin_1,
         (unsigned)bus->pin_2,
         s_od_nfc_has_pwr_pin ? "yes" : "no");
}

static void od_nfc_init_sequence(void)
{
  /* Pin handles for the power/park sequencing this function owns; transactions go by bus. */
  GPIO_Port_TypeDef sp = s_od_nfc_scl_port;
  uint8_t sn = s_od_nfc_scl_pin;
  GPIO_Port_TypeDef dp = s_od_nfc_sda_port;
  uint8_t dn = s_od_nfc_sda_pin;
  const uint8_t bus_id = s_od_nfc_bus_instance;

  if (!s_od_nfc_enabled) {
    return;
  }

  GPIO_PinModeSet(sp, sn, gpioModeWiredAndFilter, 0);
  GPIO_PinModeSet(dp, dn, gpioModeWiredAndFilter, 0);
  if (s_od_nfc_has_pwr_pin) {
    GPIO_PinModeSet(s_od_nfc_pwr_port, s_od_nfc_pwr_pin, gpioModePushPull, 1);
    sl_udelay_wait((uint32_t)s_od_nfc_power_on_delay_ms * 1000u);
  } else {
    sl_udelay_wait(10000);
  }

  od_nfc_tnb132m_prime_type3(bus_id);

#if OD_TNB132M_BOOT_PROBE
  sl_udelay_wait(2000);
#if OD_TNB132M_WRITE_NDEF
  (void)od_nfc_write_ndef_text_en(sp, sn, dp, dn, OD_TNB132M_NDEF_TEXT);
  sl_udelay_wait(50000);
  od_nfc_tnb132m_prime_type3(bus_id);
  sl_udelay_wait(2000);
#endif
  od_nfc_boot_dump_ndef_t3(sp, sn, dp, dn);
  sl_udelay_wait(1000);
#endif

  sl_udelay_wait(20000);

  {
    /* Close the byte-offset window again. Result discarded, as it always was. */
    static const uint8_t close_window[2] = { 0x21u, 0x01u };
    (void)od_hal_i2c_write(bus_id, 0x30u, close_window, (uint16_t)sizeof close_window);
  }

  sl_udelay_wait(14000);
  (void)od_nfc_field_detect_refresh(od_hal_uptime_ms(), true);

  if (s_od_nfc_has_pwr_pin) {
    GPIO_PinOutClear(s_od_nfc_pwr_port, s_od_nfc_pwr_pin);
    GPIO_PinModeSet(s_od_nfc_pwr_port, s_od_nfc_pwr_pin, gpioModeInput, 1);
  }
  GPIO_PinModeSet(sp, sn, gpioModeInput, 1);
  GPIO_PinModeSet(dp, dn, gpioModeInput, 1);
}

static bool od_nfc_read_record_raw(uint8_t *type_out, uint8_t *out, uint16_t *io_len, uint16_t out_max)
{
  uint8_t ai[16];
  uint8_t *data = s_od_nfc_read_data;
  uint32_t ln;
  uint16_t off;
  uint16_t tlen;
  uint16_t plen;
  uint16_t copy_len;
  bool sr;
  CORE_DECLARE_IRQ_STATE;

  if (type_out == NULL || io_len == NULL || out == NULL) {
    return false;
  }

  CORE_ENTER_CRITICAL();

  GPIO_PinModeSet(s_od_nfc_scl_port, s_od_nfc_scl_pin, gpioModeWiredAndFilter, 0);
  GPIO_PinModeSet(s_od_nfc_sda_port, s_od_nfc_sda_pin, gpioModeWiredAndFilter, 0);
  if (s_od_nfc_has_pwr_pin) {
    GPIO_PinModeSet(s_od_nfc_pwr_port, s_od_nfc_pwr_pin, gpioModePushPull, 1);
    sl_udelay_wait(40000);
  } else {
    sl_udelay_wait(10000);
  }

  od_nfc_tnb132m_prime_type3(s_od_nfc_bus_instance);
  sl_udelay_wait(2000);
  if (!od_nfc_type3_paged_block_read16(s_od_nfc_bus_instance, 0x48u, 0x00u, ai)) {
    CORE_EXIT_CRITICAL();
    return false;
  }
  if ((ai[0] & 0xF0u) != 0x10u) {
    CORE_EXIT_CRITICAL();
    return false;
  }

  ln = ((uint32_t)ai[11] << 16) | ((uint32_t)ai[12] << 8) | (uint32_t)ai[13];
  if (ln == 0u || ln > sizeof(s_od_nfc_read_data)) {
    CORE_EXIT_CRITICAL();
    return false;
  }
  for (uint16_t b = 0; b < (uint16_t)((ln + 15u) / 16u); b++) {
    uint8_t byte_off = (uint8_t)(0x10u + b * 0x10u);
    (void)od_nfc_type3_paged_block_read16(s_od_nfc_bus_instance, 0x48u, 0x00u, s_od_nfc_read_throwaway);
    sl_udelay_wait(500);
    if (!od_nfc_type3_paged_block_read16(s_od_nfc_bus_instance, 0x40u, byte_off, &data[b * 16u])) {
      CORE_EXIT_CRITICAL();
      return false;
    }
  }

  CORE_EXIT_CRITICAL();

  if (ln < 3u) {
    return false;
  }
  sr = (data[0] & 0x10u) != 0u;
  if (!sr) {
    return false;
  }
  /* IL (payload ID length field present): unsupported — return verbatim NDEF. */
  if ((data[0] & 0x08u) != 0u) {
    if (ln > out_max) {
      return false;
    }
    *io_len = (uint16_t)ln;
    *type_out = OD_NFC_REC_RAW_NDEF;
    memcpy(out, data, *io_len);
    return true;
  }

  tlen = data[1];
  plen = data[2];
  off = 3u;
  if (((uint32_t)off + (uint32_t)tlen + (uint32_t)plen) > ln) {
    return false;
  }

  switch (data[0] & 7u) {
  case 2u: /* NDEF MIME (Media-type): host payload = type string + MIME body byte-for-byte */
  {
    uint16_t out_pack;
    *type_out = OD_NFC_REC_MIME;
    if (plen > 255u || tlen == 0u) {
      return false;
    }
    out_pack = (uint16_t)(1u + tlen + plen);
    if (out_pack > out_max) {
      return false;
    }
    out[0] = tlen;
    memcpy(&out[1], &data[off], tlen);
    memcpy(&out[1u + tlen], &data[(uint16_t)(off + tlen)], plen);
    *io_len = out_pack;
    return true;
  }

  case 1u:
    break;

  default: /* TNF ≠ Well-known/MIME SR: verbatim NDEF (future-proof passthrough). */
    if (ln > out_max) {
      return false;
    }
    *io_len = (uint16_t)ln;
    *type_out = OD_NFC_REC_RAW_NDEF;
    memcpy(out, data, *io_len);
    return true;
  }

  /* Well-known SR (already bounds-checked above). */

  if (tlen == 1u && data[off] == 'T') {
    uint8_t status;
    uint8_t lang_len;
    *type_out = OD_NFC_REC_TEXT;
    off = (uint16_t)(off + 1u);
    if (plen < 1u) {
      return false;
    }
    status = data[off];
    lang_len = status & 0x3Fu;
    if ((uint16_t)(1u + lang_len) > plen) {
      return false;
    }
    off = (uint16_t)(off + 1u + lang_len);
    copy_len = (uint16_t)(plen - 1u - lang_len);
  } else if (tlen == 1u && data[off] == 'U') {
    uint8_t uri_prefix;
    *type_out = OD_NFC_REC_URI;
    off = (uint16_t)(off + 1u);
    if (plen < 1u) {
      return false;
    }
    uri_prefix = data[off];
    if (uri_prefix != 0x00u) {
      return false;
    }
    off = (uint16_t)(off + 1u);
    copy_len = (uint16_t)(plen - 1u);
  } else {
    uint16_t raw_len;
    *type_out = OD_NFC_REC_WELL_KNOWN_RAW;
    raw_len = (uint16_t)(1u + tlen + plen);
    if (raw_len > out_max) {
      return false;
    }
    if (raw_len == 0u) {
      *io_len = 0u;
      return true;
    }
    out[0] = tlen;
    copy_len = (uint16_t)(raw_len - 1u);
    memcpy(&out[1], &data[off], copy_len);
    *io_len = raw_len;
    return true;
  }

  if (copy_len > out_max) {
    return false;
  }
  memcpy(out, &data[off], copy_len);
  *io_len = copy_len;
  return true;
}

static bool od_nfc_write_record_raw(uint8_t rec_type, const uint8_t *data, uint16_t data_len)
{
  uint8_t ai[16] = { 0 };
  uint8_t cur_ai[16];
  uint8_t *blocks = s_od_nfc_write_blocks;
  uint16_t sum;
  uint16_t record_len;
  uint16_t payload_len;
  uint8_t need_blocks;
  uint8_t i;
  CORE_DECLARE_IRQ_STATE;

  if (data == NULL || data_len == 0u) {
    return false;
  }
  /* Defense-in-depth: bound data_len so the uint16_t payload_len math below
   * (1 + hdr + data_len) cannot wrap and overrun s_od_nfc_write_blocks. Callers
   * validate too, but this keeps the record builder memory-safe on its own. */
  if (data_len > sizeof(s_od_nfc_write_blocks)) {
    return false;
  }
  memset(blocks, 0, sizeof(s_od_nfc_write_blocks));

  if (rec_type == OD_NFC_REC_TEXT) {
    payload_len = (uint16_t)(1u + 2u + data_len);
    if (payload_len > 255u || payload_len > (uint16_t)(sizeof(s_od_nfc_write_blocks) - 4u)) {
      return false;
    }
    record_len = (uint16_t)(4u + payload_len);
    blocks[0] = 0xD1u;
    blocks[1] = 0x01u;
    blocks[2] = (uint8_t)payload_len;
    blocks[3] = 0x54u;
    blocks[4] = 0x02u;
    blocks[5] = (uint8_t)'e';
    blocks[6] = (uint8_t)'n';
    memcpy(&blocks[7], data, data_len);
  } else if (rec_type == OD_NFC_REC_URI) {
    payload_len = (uint16_t)(1u + data_len);
    if (payload_len > 255u || payload_len > (uint16_t)(sizeof(s_od_nfc_write_blocks) - 4u)) {
      return false;
    }
    record_len = (uint16_t)(4u + payload_len);
    blocks[0] = 0xD1u;
    blocks[1] = 0x01u;
    blocks[2] = (uint8_t)payload_len;
    blocks[3] = 0x55u;
    blocks[4] = 0x00u;
    memcpy(&blocks[5], data, data_len);
  } else if (rec_type == OD_NFC_REC_WELL_KNOWN_RAW) {
    uint8_t type_len;
    uint16_t raw_payload_len;
    if (data_len < 2u) {
      return false;
    }
    type_len = data[0];
    if (type_len == 0u || (uint16_t)(1u + type_len) > data_len) {
      return false;
    }
    raw_payload_len = (uint16_t)(data_len - 1u - type_len);
    if (raw_payload_len > 255u) {
      return false;
    }
    record_len = (uint16_t)(3u + type_len + raw_payload_len);
    if (record_len > sizeof(s_od_nfc_write_blocks)) {
      return false;
    }
    blocks[0] = 0xD1u;
    blocks[1] = type_len;
    blocks[2] = (uint8_t)raw_payload_len;
    memcpy(&blocks[3], &data[1], type_len);
    if (raw_payload_len > 0u) {
      memcpy(&blocks[3u + type_len], &data[1u + type_len], raw_payload_len);
    }
  } else if (rec_type == OD_NFC_REC_MIME) {
    uint8_t mime_tl;
    uint16_t body_len;

    if (data_len < 3u) {
      return false;
    }
    mime_tl = data[0];
    if (mime_tl == 0u || (uint16_t)(1u + mime_tl) > data_len) {
      return false;
    }
    body_len = (uint16_t)(data_len - 1u - mime_tl);
    if (body_len > 255u) {
      return false;
    }
    record_len = (uint16_t)(3u + mime_tl + body_len);
    if (record_len > sizeof(s_od_nfc_write_blocks)) {
      return false;
    }
    blocks[0] = 0xD2u; /* MB | ME | SR ; TNF = MIME */
    blocks[1] = mime_tl;
    blocks[2] = (uint8_t)body_len;
    memcpy(&blocks[3], &data[1], mime_tl);
    if (body_len > 0u) {
      memcpy(&blocks[3u + mime_tl], &data[1u + mime_tl], body_len);
    }
  } else if (rec_type == OD_NFC_REC_RAW_NDEF) {
    record_len = data_len;
    if (record_len == 0u || record_len > sizeof(s_od_nfc_write_blocks)) {
      return false;
    }
    memcpy(blocks, data, record_len);
  } else {
    return false;
  }
  /* The chip takes the offset of a block as one byte, and the record starts at 0x10. */
  if (record_len > 15u * 16u) {
    return false;
  }

  CORE_ENTER_CRITICAL();

  GPIO_PinModeSet(s_od_nfc_scl_port, s_od_nfc_scl_pin, gpioModeWiredAndFilter, 0);
  GPIO_PinModeSet(s_od_nfc_sda_port, s_od_nfc_sda_pin, gpioModeWiredAndFilter, 0);
  if (s_od_nfc_has_pwr_pin) {
    GPIO_PinModeSet(s_od_nfc_pwr_port, s_od_nfc_pwr_pin, gpioModePushPull, 1);
    sl_udelay_wait(40000);
  } else {
    sl_udelay_wait(10000);
  }

  od_nfc_tnb132m_prime_type3(s_od_nfc_bus_instance);
  sl_udelay_wait(2000);

  ai[0] = 0x10u;
  ai[1] = 0x02u;
  ai[2] = 0x01u;
  ai[3] = 0x00u;
  ai[4] = 0x3Cu;
  ai[11] = (uint8_t)((record_len >> 16) & 0xFFu);
  ai[12] = (uint8_t)((record_len >> 8) & 0xFFu);
  ai[13] = (uint8_t)(record_len & 0xFFu);

  if (od_nfc_type3_paged_block_read16(s_od_nfc_bus_instance, 0x48u, 0x00u, cur_ai)
      && (cur_ai[0] & 0xF0u) == 0x10u) {
    ai[10] = cur_ai[10];
  }
  sum = 0u;
  for (i = 0u; i < 14u; i++) {
    sum = (uint16_t)(sum + ai[i]);
  }
  ai[14] = (uint8_t)(sum >> 8);
  ai[15] = (uint8_t)(sum & 0xFFu);

  if (!od_nfc_type3_paged_block_write16(s_od_nfc_bus_instance, 0x48u, 0x00u, ai)) {
    CORE_EXIT_CRITICAL();
    return false;
  }
  sl_udelay_wait(10000);
  need_blocks = (uint8_t)((record_len + 15u) / 16u);
  for (i = 0u; i < need_blocks; i++) {
    uint8_t byte_off = (uint8_t)(0x10u + i * 0x10u);
    if (!od_nfc_type3_paged_block_write16(s_od_nfc_bus_instance, 0x40u, byte_off, &blocks[i * 16u])) {
      CORE_EXIT_CRITICAL();
      return false;
    }
    sl_udelay_wait(10000);
  }

  CORE_EXIT_CRITICAL();
  return true;
}

static void od_flash_autoinit_from_config(const struct GlobalConfig *cfg)
{
  s_od_flash_enabled = false;
  if (cfg == NULL || !cfg->loaded || cfg->flash_config_count == 0u) {
    OD_DIAG("[OD][FLASH] no flash config packet (0x2B); flash deep-sleep config disabled\r\n");
    return;
  }
  const struct FlashConfig *flash_cfg = od_nor_record_select(cfg->flash_configs,
                                                            cfg->flash_config_count, NULL);
  if (flash_cfg == NULL) {
    OD_DIAG("[OD][FLASH] no selectable NOR flash config\r\n");
    return;
  }
  if (!od_pin_decode(flash_cfg->mosi_pin, &s_od_flash_mosi_port, &s_od_flash_mosi_pin)
      || !od_pin_decode(flash_cfg->sck_pin, &s_od_flash_sck_port, &s_od_flash_sck_pin)
      || !od_pin_decode(flash_cfg->cs_pin, &s_od_flash_cs_port, &s_od_flash_cs_pin)) {
    OD_DIAG("[OD][FLASH] bad MOSI/SCK/CS pins in flash config; flash deep-sleep config disabled\r\n");
    return;
  }
  s_od_flash_enabled = true;
  OD_DIAG("[OD][FLASH] enabled mosi=0x%02X sck=0x%02X cs=0x%02X\r\n",
         (unsigned)flash_cfg->mosi_pin, (unsigned)flash_cfg->sck_pin, (unsigned)flash_cfg->cs_pin);
}

static void od_flash_enter_deep_sleep(void)
{
  uint8_t cmd = 0xB9u;

  if (!s_od_flash_enabled) {
    return;
  }

  GPIO_PinModeSet(s_od_flash_mosi_port, s_od_flash_mosi_pin, gpioModePushPull, 0);
  GPIO_PinModeSet(s_od_flash_sck_port, s_od_flash_sck_pin, gpioModePushPull, 0);
  GPIO_PinModeSet(s_od_flash_cs_port, s_od_flash_cs_pin, gpioModePushPull, 1);

  GPIO_PinOutClear(s_od_flash_cs_port, s_od_flash_cs_pin);
  for (uint8_t bit = 0; bit < 8u; bit++) {
    bool one = (cmd & 0x80u) != 0u;
    if (one) {
      GPIO_PinOutSet(s_od_flash_mosi_port, s_od_flash_mosi_pin);
    } else {
      GPIO_PinOutClear(s_od_flash_mosi_port, s_od_flash_mosi_pin);
    }
    cmd <<= 1;
    sl_udelay_wait(1);
    GPIO_PinOutSet(s_od_flash_sck_port, s_od_flash_sck_pin);
    sl_udelay_wait(1);
    GPIO_PinOutClear(s_od_flash_sck_port, s_od_flash_sck_pin);
  }
  GPIO_PinOutSet(s_od_flash_cs_port, s_od_flash_cs_pin);
  sl_udelay_wait(30);
}

static void od_init_aux_peripherals(void)
{
  CMU_ClockEnable(cmuClock_GPIO, true);

  od_nfc_autoinit_from_config(&s_od_global_config);
  od_nfc_init_sequence();
  od_flash_autoinit_from_config(&s_od_global_config);

  od_flash_enter_deep_sleep();

  if (s_od_flash_enabled) {
    /* Park external flash SPI lines in passive states. */
    GPIO_PinModeSet(s_od_flash_mosi_port, s_od_flash_mosi_pin, gpioModeInputPull, 1);
    GPIO_PinModeSet(s_od_flash_sck_port, s_od_flash_sck_pin, gpioModeInputPull, 0);
    GPIO_PinModeSet(s_od_flash_cs_port, s_od_flash_cs_pin, gpioModeInputPull, 1);
  }
}

const struct GlobalConfig *opendisplay_get_global_config(void)
{
  return &s_od_global_config;
}

void opendisplay_ble_reload_config_from_nvm(void)
{
  od_imgstore_unmount();
  if (!loadGlobalConfig(&s_od_global_config)) {
    OD_DIAG("[OD] config: reload after save failed\r\n");
  }

  /* REBUILD BEFORE ANYTHING READS CONFIG BYTES. od_cfg_index holds byte offsets into the
   * stored payload, so after a write they describe the PREVIOUS config. Two configs that both
   * carry drive packets resolve stale offsets to plausible wrong bytes rather than to an
   * error -- the failure that does not announce itself. */
  (void)od_cfg_index_build();

  /* Each network's address and payload are derived from its key, which a config write can
   * change. Invalidate first or the sync sees "already started" and keeps advertising the
   * old key. */
  od_net_a_invalidate();
  od_net_a_sync(od_config_findmy(&s_od_global_config));
  od_net_g_invalidate();
  od_net_g_sync(od_config_findmy(&s_od_global_config));
  /* After od_cfg_index_build: the table is read through that index, so reloading
   * in the other order would validate against the previous config's offsets. */
  od_action_reload(od_hal_uptime_ms());

  od_buttons_init_from_config();
  opendisplay_display_park_pins();
  od_flash_store_mount(&s_od_global_config);
  opendisplay_led_init();
  /* A live config change is a reboot as far as a host is concerned, as on nordic-zephyr and
   * esp32-idf: the flag tells a scanner that kept the config to read it again. The advertisement
   * picks it up when advertising restarts after this connection closes. */
  reboot_flag = 1u;
  /* Not while claim mode owns the panel, nor while a power-cycle pattern holds the boot screen
   * back: the loop requests it once the pattern can no longer continue. */
  if (!od_claim_mode_active() && !s_boot_screen_deferred) {
    opendisplay_display_boot_request();
  }
}

void opendisplay_ble_config_changed(void)
{
  s_config_changed = true;
}

static sl_status_t od_apply_advertising_timing(uint8_t adv_handle, uint32_t now_ms)
{
  sl_status_t sc;
  uint16_t min_slots;
  uint16_t max_slots;

  if (adv_handle == 0xFFu) {
    return SL_STATUS_OK;
  }
  s_adv_timing_boosted = (s_adv_boost_until_ms != 0u && now_ms < s_adv_boost_until_ms);
  if (s_adv_timing_boosted) {
    min_slots = OD_ADV_INTERVAL_BOOST_MIN;
    max_slots = OD_ADV_INTERVAL_BOOST_MAX;
  } else {
    s_adv_boost_until_ms = 0u;
    min_slots = OD_ADV_INTERVAL_IDLE_SLOTS;
    max_slots = OD_ADV_INTERVAL_IDLE_SLOTS;
  }
  sc = sl_bt_advertiser_set_timing(adv_handle, min_slots, max_slots, 0, 0);
  if (sc != SL_STATUS_OK) {
    OD_DIAG("[OD] advertiser_set_timing sc=0x%04lX\r\n", (unsigned long)sc);
  }
  return sc;
}

/* The shared boost seam (shared/core/od_adv_app.h). This target DOES have a fast-advertising
 * window -- 20-30 ms against a 1000 ms idle -- so unlike ESP32 it is not a no-op.
 *
 * Samples the clock itself rather than taking it, because the seam is context-free by contract:
 * a caller reached from an interrupt has no now_ms to pass. */
void od_adv_app_boost(void)
{
  s_adv_boost_until_ms = od_hal_uptime_ms() + OD_ADV_BOOST_MS;
}

/* Loop-side half of the boost: restores the idle interval once the window closes. Named for the
 * interval it reconciles rather than for the boost, matching Nordic's
 * opendisplay_ble_advertising_tick() -- and so that "one boost ENTRY POINT" stays a rule about
 * entry points, which a loop reconciler is not. */
static void od_advertising_interval_tick(uint8_t adv_handle, uint32_t now_ms)
{
  bool boosting = (s_adv_boost_until_ms != 0u && now_ms < s_adv_boost_until_ms);

  /* Both edges: a boost requested without a publish (claim mode, SECURITY_V2 7.3) engages here,
   * and an expired one drops back to the idle interval. */
  if (boosting == s_adv_timing_boosted) {
    return;
  }
  if (!od_advertising_api_ok(od_apply_advertising_timing(adv_handle, now_ms),
                             "advertising boost timing")) {
    return;
  }
  if (g_connection == 0xFFu && !s_adv_paused) {
    (void)sl_bt_advertiser_stop(adv_handle);
    (void)od_advertising_restart_ok(sl_bt_legacy_advertiser_start(
                                       adv_handle, sl_bt_legacy_advertiser_connectable),
                                   "advertising boost restart");
  }
}

static void chip_id_hex6(char out[7])
{
  uint64_t u = SYSTEM_GetUnique();
  uint32_t id = (uint32_t)(u & 0xFFFFFFu);
  *od_fmt_hex(out, id, 6u) = '\0';
}

static void update_msd_payload(bool quick)
{
  float chip_temperature = EMU_TemperatureGet();
  uint32_t now_ms = od_hal_uptime_ms();
  bool measure_batt = !quick
                      && ((s_batt_voltage_mv_cache == 0u)
                          || ((now_ms - s_last_batt_measure_ms) > OD_MSD_UPDATE_INTERVAL_MS));
  struct od_advert_inputs adv_in;
  struct od_advert_device_state adv_st;
  uint32_t sample;
  IADC_Init_t init = IADC_INIT_DEFAULT;
  IADC_AllConfigs_t initAllConfigs = IADC_ALLCONFIGS_DEFAULT;
  IADC_InitSingle_t initSingle = IADC_INITSINGLE_DEFAULT;
  IADC_SingleInput_t initSingleInput = IADC_SINGLEINPUT_DEFAULT;

  if (measure_batt) {
    CMU_ClockEnable(cmuClock_IADC0, true);
    IADC_reset(IADC0);
    /* What CMU_ClockSelectSet(cmuClock_IADCCLK, cmuSelect_FSRCO) does, without linking its
     * every-clock switch (~800 B) for this one call. */
    CMU->IADCCLKCTRL = (CMU->IADCCLKCTRL & ~_CMU_IADCCLKCTRL_CLKSEL_MASK)
                       | CMU_IADCCLKCTRL_CLKSEL_FSRCO;
    init.warmup = iadcWarmupNormal;
    init.srcClkPrescale = IADC_calcSrcClkPrescale(IADC0, 20000000, 0);
    initAllConfigs.configs[0].reference = iadcCfgReferenceInt1V2;
    initAllConfigs.configs[0].vRef = 1210;
    initAllConfigs.configs[0].osrHighSpeed = iadcCfgOsrHighSpeed2x;
    initAllConfigs.configs[0].analogGain = iadcCfgAnalogGain1x;
    initAllConfigs.configs[0].adcClkPrescale = IADC_calcAdcClkPrescale(
      IADC0, 10000000, 0, iadcCfgModeNormal, init.srcClkPrescale);
    initSingleInput.posInput = iadcPosInputAvdd;
    initSingleInput.negInput = iadcNegInputGnd;
    IADC_init(IADC0, &init, &initAllConfigs);
    IADC_initSingle(IADC0, &initSingle, &initSingleInput);
    IADC_command(IADC0, iadcCmdStartSingle);
    while ((IADC0->STATUS & (_IADC_STATUS_CONVERTING_MASK | _IADC_STATUS_SINGLEFIFODV_MASK))
           != IADC_STATUS_SINGLEFIFODV) {
    }
    sample = IADC_pullSingleFifoResult(IADC0).data;
    s_batt_voltage_mv_cache = (uint16_t)((sample * 4u * 1200u) / 4095u);
    s_last_batt_measure_ms = now_ms;
    IADC_command(IADC0, iadcCmdStopSingle);
    IADC_reset(IADC0);
    CMU_ClockEnable(cmuClock_IADC0, false);
  }
  /* Encoding -- company id, the 0.5 C / -40 C temperature step, the 10-bit battery split across
   * battery_voltage_low and status bit0, the status bit positions -- is shared/core/od_advert.c.
   * What stays here is acquisition: the die temperature and the IADC read above, which are the
   * only parts of this that are the BG22's own. */
  memset(&adv_in, 0, sizeof(adv_in));
  adv_in.dynamic = dynamic_return;
  adv_in.chip_temperature_c = chip_temperature;
  adv_in.battery_10mv = od_advert_battery_10mv_from_mv(s_batt_voltage_mv_cache);
  adv_in.reboot_flag = (reboot_flag != 0u);
  adv_in.connection_requested = (connection_requested != 0u);
  adv_in.loop_counter = msd_loop_counter;
  /* Status bits 2 (CLAIM_MODE) and 3 (SESSION_REQUIRED): SECURITY_V2 5.3, shared. */
  od_advert_device_state_now(&adv_st);
  od_advert_apply_device_state(&adv_in, &adv_st);
  od_advert_build(&adv_in, msd_payload);

  msd_loop_counter = od_advert_advance_counter(msd_loop_counter);
}

static sl_status_t set_gap_device_name(const char *name)
{
  size_t len = strlen(name);
  return sl_bt_gatt_server_write_attribute_value(gattdb_device_name, 0, len, (const uint8_t *)name);
}

static sl_status_t install_opendisplay_gatt(void)
{
  uint16_t session;
  uint16_t svc;
  uint16_t ch_pipe;
  sl_bt_uuid_16_t uuid_svc = { .data = { 0x46, 0x24 } };
  sl_bt_uuid_16_t uuid_pipe = { .data = { 0x46, 0x24 } };
  uint8_t pipe_init = 0;
  sl_status_t sc;

  sc = sl_bt_gattdb_new_session(&session);
  if (sc != SL_STATUS_OK) {
    return sc;
  }

  sc = sl_bt_gattdb_add_service(session,
                                sl_bt_gattdb_primary_service,
                                0,
                                sizeof(uuid_svc.data),
                                uuid_svc.data,
                                &svc);
  if (sc != SL_STATUS_OK) {
    (void)sl_bt_gattdb_abort(session);
    return sc;
  }

  sc = sl_bt_gattdb_add_uuid16_characteristic(session,
                                              svc,
                                              SL_BT_GATTDB_CHARACTERISTIC_READ
                                                | SL_BT_GATTDB_CHARACTERISTIC_WRITE
                                                | SL_BT_GATTDB_CHARACTERISTIC_WRITE_NO_RESPONSE
                                                | SL_BT_GATTDB_CHARACTERISTIC_NOTIFY,
                                              0,
                                              0,
                                              uuid_pipe,
                                              sl_bt_gattdb_variable_length_value,
                                              OD_BLE_MAX_FRAME - 3u,
                                              1,
                                              &pipe_init,
                                              &ch_pipe);
  if (sc != SL_STATUS_OK) {
    (void)sl_bt_gattdb_abort(session);
    return sc;
  }

  sc = sl_bt_gattdb_start_service(session, svc);
  if (sc != SL_STATUS_OK) {
    (void)sl_bt_gattdb_abort(session);
    return sc;
  }

  sc = sl_bt_gattdb_commit(session);
  if (sc != SL_STATUS_OK) {
    return sc;
  }

  g_od_pipe_char = ch_pipe;
  return SL_STATUS_OK;
}

static sl_status_t build_and_apply_adv(uint8_t adv_set, const char *name, bool quick)
{
  uint8_t adv[31];
  uint8_t sr[31];
  size_t ai = 0;
  size_t si = 0;
  size_t nl = strlen(name);
  sl_status_t sc;

  update_msd_payload(quick);

  adv[ai++] = 2u;
  adv[ai++] = 0x01u;
  adv[ai++] = 0x06u;

  /* The AD structure is the 0xFF type byte plus the 16 MSD bytes. Copied whole: bytes 0-1 of
   * msd_payload ARE the company id, so writing it again here was a second definition of the
   * constant that could disagree with the encoder's. */
  adv[ai++] = 1u + OD_ADVERT_MSD_LEN;
  adv[ai++] = 0xFFu;
  memcpy(&adv[ai], msd_payload, OD_ADVERT_MSD_LEN);
  ai += OD_ADVERT_MSD_LEN;

  if (ai + 2 + nl > sizeof(adv)) {
    nl = sizeof(adv) - ai - 2;
  }
  adv[ai++] = (uint8_t)(1 + nl);
  adv[ai++] = 0x09u;
  memcpy(&adv[ai], name, nl);
  ai += nl;

  sr[si++] = 3u;
  sr[si++] = 0x03u;
  sr[si++] = 0x46u;
  sr[si++] = 0x24u;

  sc = sl_bt_legacy_advertiser_set_data(adv_set,
                                        sl_bt_advertiser_advertising_data_packet,
                                        ai,
                                        adv);
  if (sc != SL_STATUS_OK) {
    OD_DIAG("[OD] legacy_advertiser_set_data(adv) sc=0x%04lX len=%u\r\n",
           (unsigned long)sc, (unsigned)ai);
    return sc;
  }
  sc = sl_bt_legacy_advertiser_set_data(adv_set,
                                        sl_bt_advertiser_scan_response_packet,
                                        si,
                                        sr);
  if (sc != SL_STATUS_OK) {
    OD_DIAG("[OD] legacy_advertiser_set_data(sr) sc=0x%04lX len=%u\r\n",
           (unsigned long)sc, (unsigned)si);
  }
  return sc;
}

void opendisplay_ble_boot_screen_due(bool due)
{
  CMU_ClockEnable(cmuClock_BURAM, true);
  OD_BOOT_DRAWS_REG = OD_BOOT_DRAWS_MAGIC | (due ? 0u : OD_BOOT_DRAWS_MAX);
}

/* Whether this start may draw: the boot screen and the picture of a BOOT action. A start after a
 * brown-out may only while the boot screen is still due, because the contact of a new battery
 * bounces. A weak battery cannot carry the refresh and restarts the tag in the middle of it, before
 * it advertises: after OD_BOOT_DRAWS_MAX starts, or if the register is lost, the panel keeps what it
 * shows. */
static bool od_boot_may_draw(void)
{
  CMU_ClockEnable(cmuClock_BURAM, true);
  const uint32_t draws = OD_BOOT_DRAWS_REG ^ OD_BOOT_DRAWS_MAGIC;
  if (draws >= OD_BOOT_DRAWS_MAX) {
    return false;
  }
  OD_BOOT_DRAWS_REG = OD_BOOT_DRAWS_MAGIC | (draws + 1u);
  return true;
}

static void adv_wait_timer_expired(sl_sleeptimer_timer_handle_t *handle, void *data)
{
  (void)handle;
  (void)data;
  s_adv_wait_over = true;
  app_proceed();
}

/* The first advert of a start. The start keeps the CPU busy and pulls the supply of a weak battery
 * down, so far that the transmitter resets the tag. After a brown-out the CPU sleeps first, which
 * lets the supply recover; od_advertising_wait_tick() then goes on the air. */
static bool od_advertising_first_start(uint8_t adv_handle)
{
  if ((od_hal_reset_cause() & OD_HAL_RESET_BROWNOUT) != 0u &&
      sl_sleeptimer_start_timer_ms(&s_adv_wait_timer, OD_ADV_BROWNOUT_WAIT_MS,
                                   adv_wait_timer_expired, NULL, 0u, 0u) == SL_STATUS_OK) {
    s_adv_paused = true;
    return true;
  }
  return od_advertising_api_ok(
      sl_bt_legacy_advertiser_start(adv_handle, sl_bt_legacy_advertiser_connectable),
      "boot advertising start");
}

static void od_advertising_wait_tick(void)
{
  if (!s_adv_wait_over) {
    return;
  }
  s_adv_wait_over = false;
  if (s_adv_paused) {
    opendisplay_ble_set_connectable(true);
  }
}

void opendisplay_ble_on_boot(uint8_t advertising_set_handle)
{
  char hex[7];
  sl_status_t sc;
  uint16_t selected_mtu = 0u;

  od_health_init(&od_bg22_health, health_retained_load(), health_proven_load());
  if (s_health_ret.forced != 0u || s_health_ret.exhausted != 0u) {
    OD_DIAG("[OD] since power-on: %u forced updater entries (last reason %u), stack heap "
            "failures %lu, other stack resource failures %lu\r\n",
            (unsigned)(s_health_ret.forced & 0xFFu), (unsigned)((s_health_ret.forced >> 8) & 0xFFu),
            (unsigned long)(s_health_ret.exhausted & 0xFFFFu),
            (unsigned long)(s_health_ret.exhausted >> 16));
  }

  /* An API failure and a smaller selected maximum are different outcomes. The first means the
   * application cannot establish what the stack supports, so hand control to the independently
   * installed Gecko AppLoader. The second is a valid stack result: continue with the selected
   * ceiling and let each connection narrow it further through ATT MTU exchange. */
  sc = sl_bt_gatt_server_set_max_mtu(OD_BLE_MAX_FRAME, &selected_mtu);
  if (sc != SL_STATUS_OK) {
    OD_DIAG_FATAL_SC("max ATT MTU API", sc);
    od_enter_gecko_bootloader();
    return;
  }
  if (selected_mtu != OD_BLE_MAX_FRAME) {
    /* This is not an API failure. The stack enforces the resulting bound on every notification,
     * so a lower selection is a degraded operating maximum, not a broken device. */
    OD_DIAG("[OD] DEGRADED: max ATT MTU request=%u selected=%u; large replies may be refused\r\n",
           (unsigned)OD_BLE_MAX_FRAME, (unsigned)selected_mtu);
  } else {
    OD_DIAG("[OD] max ATT MTU selected=%u (value max=%u)\r\n", (unsigned)selected_mtu,
           (unsigned)(selected_mtu - 3u));
  }

  /* Eight is deliberately bounded. The app queue can contribute at most two packets per command;
   * if the stack ever accumulates more than eight, the report's overflow flag makes END fail
   * closed rather than claiming its ACK reached the air. This must precede every connection. */
  sc = sl_bt_resource_enable_connection_tx_report(8u);
  if (sc != SL_STATUS_OK) {
    /* This is a boot-time stack configuration API failure, not a peer negotiation result. Running
     * without it cannot satisfy D5's on-air completion contract, so remain recoverable through the
     * independently installed AppLoader instead of asserting or exposing a partial application. */
    OD_DIAG_FATAL_SC("connection TX report API", sc);
    od_enter_gecko_bootloader();
    return;
  }
  opendisplay_pipe_set_tx_report_available(true);

  bool config_loaded = loadGlobalConfig(&s_od_global_config);
  /* Set where the reset cause is read first: the contact can break again at any time after that. */
  if ((od_hal_reset_cause() & OD_HAL_RESET_BROWNOUT) == 0u) {
    opendisplay_ble_boot_screen_due(true);
  }
  /* SECURITY_V2 7.1 / 10.1, FACTORY_RESET.md 3.1: reset pin, boot history, a pending or
   * triggered factory reset, the boot decision and claim-mode entry, before advertising. */
  {
    struct od_security_boot_report rep;

    od_security_boot(config_loaded ? od_get_parsed_security() : NULL, config_loaded, false, &rep);
#if OD_HEALTH_UPDATE_PATTERN_SHORT_BOOTS != 0u
    s_boot_short_boots = rep.short_boots;
    s_boot_unclaimed = rep.state == OD_SEC2_UNCLAIMED;
#endif
    OD_DIAG("[OD] sec2: cause=0x%03lX k=%u state=%u claim=%u\r\n", (unsigned long)rep.cause,
            (unsigned)rep.short_boots, (unsigned)rep.state, (unsigned)rep.kind);
  }
  if (s_config_changed) {
    s_config_changed = false;
    config_loaded = loadGlobalConfig(&s_od_global_config);
  }
  if (config_loaded) {
    OD_DIAG("[OD] config: loaded displays=%u leds=%u buses=%u nfc=%u flash=%u ver=%u.%u\r\n",
           (unsigned)s_od_global_config.display_count,
           (unsigned)s_od_global_config.led_count,
           (unsigned)s_od_global_config.data_bus_count,
           (unsigned)s_od_global_config.nfc_config_count,
           (unsigned)s_od_global_config.flash_config_count,
           (unsigned)s_od_global_config.version,
           (unsigned)s_od_global_config.minor_version);
  } else {
    OD_DIAG("[OD] config: none or invalid (defaults)\r\n");
  }

  od_init_aux_peripherals();

  s_adv_handle = advertising_set_handle;
  OD_DIAG("[OD] BLE boot: adv_set=%u\r\n", (unsigned)advertising_set_handle);

  /* Boot needs the same two steps as a config write. Wiring only the write path leaves a
   * device that is findable until it reboots and silently is not afterwards -- and these
   * devices deep-sleep and reset far more often than they are reconfigured.
   *
   * After the stack is up, because od_hal_adv2 creates its advertising set on demand. After a
   * brown-out opendisplay_ble_process() starts them with the next refresh: an advert during the
   * start could reset the tag again, see od_advertising_first_start(). */
  (void)od_cfg_index_build();
  od_net_a_invalidate();
  od_net_g_invalidate();
  if ((od_hal_reset_cause() & OD_HAL_RESET_BROWNOUT) == 0u) {
    od_net_a_sync(od_config_findmy(&s_od_global_config));
    od_net_g_sync(od_config_findmy(&s_od_global_config));
  }

  od_flash_store_mount(&s_od_global_config);

  od_action_reload(od_hal_uptime_ms());
  const bool may_draw = od_boot_may_draw();
  /* Claim mode runs none of the device's own content sources (SECURITY_V2 7.4). */
  if (!od_claim_mode_active() && may_draw) {
    od_action_trigger(OD_TRIG_BOOT, 0u);
  }

  chip_id_hex6(hex);
  _Static_assert(sizeof(s_dev_name) >= sizeof(OD_NAME_PREFIX) + 6u, "GAP name buffer");
  memcpy(s_dev_name, OD_NAME_PREFIX, sizeof(OD_NAME_PREFIX) - 1u);
  memcpy(s_dev_name + sizeof(OD_NAME_PREFIX) - 1u, hex, 7u);
  OD_DIAG("[OD] GAP name: %s\r\n", s_dev_name);

  sc = set_gap_device_name(s_dev_name);
  if (sc != SL_STATUS_OK) {
    OD_DIAG("[OD] set_gap_device_name sc=0x%04lX\r\n", (unsigned long)sc);
  }
  app_assert_status(sc);

  sc = install_opendisplay_gatt();
  if (sc != SL_STATUS_OK) {
    OD_DIAG("[OD] install_opendisplay_gatt sc=0x%04lX", (unsigned long)sc);
    if (sc == SL_STATUS_NOT_SUPPORTED) {
      OD_DIAG(" (SL_STATUS_NOT_SUPPORTED: add bluetooth_feature_dynamic_gattdb)\r\n");
    } else {
      OD_DIAG("\r\n");
    }
  }
  app_assert_status(sc);
  OD_DIAG("[OD] GATT 0x2446 ok, pipe_char=%u\r\n", (unsigned)g_od_pipe_char);
  opendisplay_pipe_set_characteristic(g_od_pipe_char);

  od_buttons_init_from_config();
  opendisplay_display_park_pins();
  opendisplay_led_init();
  /* Claim mode draws its own screen; a boot that may be one step of a power-cycle pattern
   * waits until the pattern can no longer continue, so the pattern costs no refresh. */
  if (!may_draw) {
    opendisplay_display_boot_skip();
  } else if (od_claim_mode_defer_boot_screen()) {
    s_boot_screen_deferred = !od_claim_mode_active();
  } else if (!od_claim_mode_active()) {
    opendisplay_display_boot_apply();
  }

  if (!od_advertising_api_ok(build_and_apply_adv(advertising_set_handle, s_dev_name, false),
                             "boot advertising data setup")) {
    return;
  }
  OD_DIAG("[OD] advertising + scan rsp set\r\n");

  if (!od_advertising_api_ok(
          od_apply_advertising_timing(
              advertising_set_handle,
              od_hal_uptime_ms()),
          "boot advertising timing")) {
    return;
  }

  if (!od_advertising_first_start(advertising_set_handle)) {
    return;
  }
  OD_DIAG("[OD] advertising started (~1 s interval while idle)\r\n");
  od_bg22_heap_free_at_boot = (uint32_t)sl_memory_get_free_heap_size();
  od_bg22_heap_hwm_at_boot = (uint32_t)sl_memory_get_heap_high_watermark();
  OD_DIAG("[OD] heap after boot: free=%lu high-water=%lu\r\n",
          (unsigned long)od_bg22_heap_free_at_boot, (unsigned long)od_bg22_heap_hwm_at_boot);
}

static bool opendisplay_ble_restart_advertising(uint8_t advertising_set_handle)
{
  sl_status_t sc;

  if (!od_advertising_api_ok(build_and_apply_adv(advertising_set_handle, s_dev_name, false),
                             "advertising restart data setup") ||
      !od_advertising_api_ok(
          od_apply_advertising_timing(
              advertising_set_handle,
              od_hal_uptime_ms()),
          "advertising restart timing")) {
    return false;
  }
  sc = sl_bt_legacy_advertiser_start(advertising_set_handle,
                                     sl_bt_legacy_advertiser_connectable);
  if (!od_advertising_restart_ok(sc, "advertising restart")) {
    return false;
  }
  return true;
}

static void health_enter_update(void)
{
  health_retain(od_bg22_health.forced, od_bg22_health.reason);
  OD_DIAG("[OD] HEALTH: GATT not served (reason %u, %u dead links, %lu stack heap failures): "
          "entering the AppLoader\r\n", (unsigned)od_bg22_health.reason,
          (unsigned)od_bg22_health.dead_links, (unsigned long)od_bg22_health.heap_failures);
  opendisplay_ble_schedule_dfu();
}

void opendisplay_ble_on_event(sl_bt_msg_t *evt)
{
  const uint32_t id = SL_BT_MSG_ID(evt->header);

  opendisplay_pipe_handle_gatt_event(evt);

  if (health_is_gatt_event(id)) {
    od_health_att_seen(&od_bg22_health);
  }
  switch (id) {
    case sl_bt_evt_system_resource_exhausted_id:
      /* Handled, not ignored: it feeds the health gate (a heap failure on a link that carries
       * no ATT is the stranding) and the retained counters a debugger reads. */
      od_health_stack_heap_failure(
          &od_bg22_health, evt->data.evt_system_resource_exhausted.num_heap_allocation_failures);
      health_retain_exhausted(
          evt->data.evt_system_resource_exhausted.num_heap_allocation_failures,
          (uint32_t)evt->data.evt_system_resource_exhausted.num_buffers_discarded +
              evt->data.evt_system_resource_exhausted.num_buffer_allocation_failures +
              evt->data.evt_system_resource_exhausted.num_message_allocation_failures);
      OD_DIAG("[OD] stack resource exhausted: discarded=%u buf_fail=%u heap_fail=%u msg_fail=%u\r\n",
              (unsigned)evt->data.evt_system_resource_exhausted.num_buffers_discarded,
              (unsigned)evt->data.evt_system_resource_exhausted.num_buffer_allocation_failures,
              (unsigned)evt->data.evt_system_resource_exhausted.num_heap_allocation_failures,
              (unsigned)evt->data.evt_system_resource_exhausted.num_message_allocation_failures);
      break;
    case sl_bt_evt_connection_opened_id:
      od_health_link_opened(&od_bg22_health, od_hal_uptime_ms());
      g_connection = evt->data.evt_connection_opened.connection;
      s_connection_open_ms = od_hal_uptime_ms();
      s_connection_timeout_close_requested = false;
      reboot_flag = 0u;
      OD_DIAG("[OD] connection opened handle=%u\r\n", (unsigned)g_connection);
      /* Connectable advertising stops automatically when this event is generated. */
      break;
    case sl_bt_evt_connection_closed_id:
      if (od_health_link_closed(&od_bg22_health, od_hal_uptime_ms()) == OD_HEALTH_RECOVER) {
        health_enter_update();
      }
      g_connection = 0xFF;
      s_connection_open_ms = 0u;
      s_connection_timeout_close_requested = false;
      /* opendisplay_pipe_handle_gatt_event() already reset the shared transport/session at the
       * top of this function. Repeating it here advances the TXQ generation twice and aborts the
       * display twice for one close event. */
      OD_DIAG("[OD] connection closed reason=0x%02X\r\n",
             (unsigned)evt->data.evt_connection_closed.reason);
      s_adv_paused = false;
      if (s_adv_handle != 0xFFu) {
        if (opendisplay_ble_restart_advertising(s_adv_handle)) {
          OD_DIAG("[OD] advertising resumed after disconnect\r\n");
        }
      }
      break;
    default:
      (void)g_od_pipe_char;
      break;
  }
}

void opendisplay_ble_set_connectable(bool connectable)
{
  if (s_adv_handle == 0xFFu) {
    return;
  }
  if (!connectable) {
    s_adv_paused = true;
    (void)sl_bt_advertiser_stop(s_adv_handle);
    app_proceed();   /* nothing on the air wakes the loop now */
    return;
  }
  s_adv_paused = false;
  if (g_connection == 0xFFu) {
    (void)opendisplay_ble_restart_advertising(s_adv_handle);
  }
}

void opendisplay_ble_schedule_dfu(void)
{
  s_pending_dfu = true;
}

void opendisplay_ble_schedule_deep_sleep(void)
{
  s_pending_deep_sleep = true;
}

void opendisplay_ble_stamp_activity(void)
{
  s_connection_open_ms = od_hal_uptime_ms();
}

void opendisplay_ble_process(void)
{
  opendisplay_pipe_process();
  opendisplay_led_process();
  health_proven_store();
  if (s_config_changed) {
    s_config_changed = false;
    opendisplay_ble_reload_config_from_nvm();
  }
  if (!s_claim_reservation && s_boot_screen_deferred && !od_claim_mode_defer_boot_screen()) {
    s_boot_screen_deferred = false;
    opendisplay_display_boot_request();
  }
  uint32_t now_ms = od_hal_uptime_ms();
  od_advertising_wait_tick();
  od_publish_button_msd(s_adv_handle, now_ms);
  if (s_adv_handle != 0xFFu) {
    od_advertising_interval_tick(s_adv_handle, now_ms);
  }
  if (od_nfc_field_detect_process(now_ms) && s_adv_handle != 0xFFu) {
    if (!od_advertising_api_ok(build_and_apply_adv(s_adv_handle, s_dev_name, false),
                               "NFC advertising data update")) {
      return;
    }
  }
  if ((now_ms - s_last_msd_refresh_ms) >= OD_MSD_UPDATE_INTERVAL_MS) {
    s_last_msd_refresh_ms = now_ms;
    if (s_adv_handle != 0xFFu) {
      /* Repeats what the stack refused at the last config change, or a removed tracker would stay
       * on air. */
      od_net_a_sync(od_config_findmy(&s_od_global_config));
      od_net_g_sync(od_config_findmy(&s_od_global_config));
      if (!od_advertising_api_ok(build_and_apply_adv(s_adv_handle, s_dev_name, false),
                                 "periodic advertising data update")) {
        return;
      }
    }
  }
  if (g_connection != 0xFFu
      && !s_connection_timeout_close_requested
      && !(s_claim_reservation && od_bc_holds_link(s_claim_reservation,
          opendisplay_pipe_connection_tag(), od_claim_app_link_id(false), od_claim_app_now_ms()))
      && (now_ms - s_connection_open_ms) >= OD_MAX_CONNECTION_MS) {
    sl_status_t sc = sl_bt_connection_close(g_connection);
    if (sc == SL_STATUS_OK) {
      s_connection_timeout_close_requested = true;
      OD_DIAG("[OD] connection timeout (%lu ms): closing handle=%u\r\n",
             (unsigned long)OD_MAX_CONNECTION_MS, (unsigned)g_connection);
    } else {
      OD_DIAG("[OD] connection timeout close failed sc=0x%04lX\r\n", (unsigned long)sc);
    }
  }

#if OD_HEALTH_UPDATE_PATTERN_SHORT_BOOTS != 0u
  if (!s_pattern_checked && now_ms >= OD_CM_T_CLEAR_MS) {
    s_pattern_checked = true;
    if (od_health_update_pattern(&od_bg22_health, s_boot_short_boots, s_boot_unclaimed)) {
      health_enter_update();
    }
  }
#endif
  if (od_bg22_may_teardown(s_pending_dfu, s_pending_deep_sleep, s_claim_reservation)) {
    if (g_connection != 0xFFu) {
      (void)sl_bt_connection_close(g_connection);
      return;
    }
    if (s_pending_dfu) {
      s_pending_dfu = false;
      OD_DIAG("[OD] DFU: entering bootloader\r\n");
      (void)od_claim_mode_before_reboot();
      od_enter_gecko_bootloader();
      return;
    }
    if (s_pending_deep_sleep) {
      s_pending_deep_sleep = false;
      if (!od_claim_mode_before_sleep()) {
        return;                      /* claim mode stays awake (SECURITY_V2 7.3) */
      }
      opendisplay_display_power_off();
      od_buttons_arm_em4_wakeup();
      od_nfc_field_detect_arm_em4_wakeup();
      EMU_EnterEM4();
    }
  }
}

uint16_t opendisplay_ble_get_app_version(void)
{
  if (fw_build_version_string() != NULL) {
    return ((uint16_t)fw_major_from_build_version() << 8) |
           fw_minor_from_build_version();
  }
  return (uint16_t)OD_APP_VERSION;
}

uint8_t opendisplay_ble_get_app_version_patch(void)
{
  if (fw_build_version_string() != NULL) {
    return fw_patch_from_build_version();
  }
  return 0;
}

void opendisplay_ble_copy_msd_bytes(uint8_t out[16])
{
  memcpy(out, msd_payload, 16);
}

bool od_nfc_app_read(uint8_t *type_out, uint8_t *data_out, uint16_t *data_len_io, uint16_t max_len)
{
  bool ok;

  if (!s_od_nfc_enabled) {
    return false;
  }
  ok = od_nfc_read_record_raw(type_out, data_out, data_len_io, max_len);

  if (s_od_nfc_has_pwr_pin) {
    GPIO_PinOutClear(s_od_nfc_pwr_port, s_od_nfc_pwr_pin);
    GPIO_PinModeSet(s_od_nfc_pwr_port, s_od_nfc_pwr_pin, gpioModeInput, 1);
  }
  GPIO_PinModeSet(s_od_nfc_scl_port, s_od_nfc_scl_pin, gpioModeInput, 1);
  GPIO_PinModeSet(s_od_nfc_sda_port, s_od_nfc_sda_pin, gpioModeInput, 1);
  return ok;
}

bool od_nfc_app_write(uint8_t type, const uint8_t *data, uint16_t data_len)
{
  bool ok;

  if (!s_od_nfc_enabled) {
    return false;
  }
  ok = od_nfc_write_record_raw(type, data, data_len);

  if (s_od_nfc_has_pwr_pin) {
    GPIO_PinOutClear(s_od_nfc_pwr_port, s_od_nfc_pwr_pin);
    GPIO_PinModeSet(s_od_nfc_pwr_port, s_od_nfc_pwr_pin, gpioModeInput, 1);
  }
  GPIO_PinModeSet(s_od_nfc_scl_port, s_od_nfc_scl_pin, gpioModeInput, 1);
  GPIO_PinModeSet(s_od_nfc_sda_port, s_od_nfc_sda_pin, gpioModeInput, 1);
  return ok;
}
