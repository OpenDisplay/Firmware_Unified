/***************************************************************************//**
 * @file
 * @brief Core application logic.
 *******************************************************************************
 * # License
 * <b>Copyright 2024 Silicon Laboratories Inc. www.silabs.com</b>
 *******************************************************************************
 *
 * SPDX-License-Identifier: Zlib
 *
 * The licensor of this software is Silicon Laboratories Inc.
 *
 * This software is provided 'as-is', without any express or implied
 * warranty. In no event will the authors be held liable for any damages
 * arising from the use of this software.
 *
 * Permission is granted to anyone to use this software for any purpose,
 * including commercial applications, and to alter it and redistribute it
 * freely, subject to the following restrictions:
 *
 * 1. The origin of this software must not be misrepresented; you must not
 *    claim that you wrote the original software. If you use this software
 *    in a product, an acknowledgment in the product documentation would be
 *    appreciated but is not required.
 * 2. Altered source versions must be plainly marked as such, and must not be
 *    misrepresented as being the original software.
 * 3. This notice may not be removed or altered from any source distribution.
 *
 ******************************************************************************/
#include "sl_bt_api.h"
#include "od_diag.h"
#include "sl_main_init.h"
#include "app_assert.h"
#include "app.h"
#include "opendisplay_display.h"
#include "od_app_deadline.h"
#include "od_ble_claim_runtime.h"
#include "od_claim_mode.h"
#include "od_bg22_secret.h"
#include "od_hal_time.h"
#include "opendisplay_ble.h"
#include "sl_sleeptimer.h"
#include <stdio.h>

// The advertising set handle allocated from Bluetooth stack.
static uint8_t advertising_set_handle = 0xff;

static sl_sleeptimer_timer_handle_t s_work_timer;

static void work_timer_expired(sl_sleeptimer_timer_handle_t *handle, void *data)
{
  (void)handle;
  (void)data;
  app_proceed();
}

// Application Init.
void app_init(void)
{
  /////////////////////////////////////////////////////////////////////////////
  // Put your additional application init code here!                         //
  // This is called once during start-up.                                    //
  /////////////////////////////////////////////////////////////////////////////
}

// Application Process Action.
void app_process_action(void)
{
  (void)app_is_process_required();
  od_claim_mode_tick();
  opendisplay_ble_process();
#if OD_CAP_BLE_CLAIM
  const uint32_t retry = od_bg22_secret_poll(od_hal_uptime_ms());
#endif
#if OD_EPD_WITH_ASYNC
  if (opendisplay_ble_claim_reserved()) {
#if OD_CAP_BLE_CLAIM
    /* Waiting up to 180 s for the peer's SUBMIT needs no CPU: its frames wake the loop, and the
     * timer brings it back for the deadline. Any peer can start a claim, so spinning here would
     * keep an unclaimed coin cell device in EM0 on demand. */
    uint32_t wait = od_bc_runtime_wait_ms();
    const uint32_t history = od_claim_mode_next_delay_ms();
    if (history < wait) {
      wait = history;
    }
    if (retry < wait) {
      wait = retry;
    }
    (void)sl_sleeptimer_stop_timer(&s_work_timer);
    if (wait != 0u && sl_sleeptimer_start_timer_ms(&s_work_timer, wait, work_timer_expired,
                                                   NULL, 0u, 0u) == SL_STATUS_OK) {
      return;
    }
#endif
    app_proceed();
    return;
  }
#endif
  /* A queued display-from-slot refresh runs HERE, not in the command handler: the panel takes
   * 10-20 s and the ACK has to be on the wire long before that, or a successful display
   * reports to the host as a timeout. */
  opendisplay_display_service();
  (void)od_action_service(od_hal_uptime_ms());
  (void)sl_sleeptimer_stop_timer(&s_work_timer);
  const uint32_t max_delay = sl_sleeptimer_get_max_ms32_conversion();
  uint32_t delay = od_app_sleep_delay(od_hal_uptime_ms(),
                                          opendisplay_display_slot_pending() &&
                                              !opendisplay_display_spi_raw_is_open(),
                                          max_delay);
#if OD_CAP_BLE_CLAIM
  if (retry < delay) {
    delay = retry;
  }
#endif
  const uint32_t history = od_claim_mode_next_delay_ms();
  if (history < delay) {
    delay = history < max_delay ? history : max_delay;
  }
  if (delay != OD_ACTION_IDLE &&
      (delay == 0u || sl_sleeptimer_start_timer_ms(&s_work_timer, delay, work_timer_expired,
                                                  NULL, 0u, 0u) != SL_STATUS_OK)) {
    app_proceed();
  }
}

/**************************************************************************//**
 * Bluetooth stack event handler.
 * This overrides the default weak implementation.
 *
 * @param[in] evt Event coming from the Bluetooth stack.
 *****************************************************************************/
void sl_bt_on_event(sl_bt_msg_t *evt)
{
  sl_status_t sc;

  switch (SL_BT_MSG_ID(evt->header)) {
    // -------------------------------
    // This event indicates the device has started and the radio is ready.
    // Do not call any stack command before receiving this boot event!
    case sl_bt_evt_system_boot_id:
      OD_DIAG("[app] sl_bt_evt_system_boot\r\n");
      sc = sl_bt_advertiser_create_set(&advertising_set_handle);
      if (sc != SL_STATUS_OK) {
        OD_DIAG("[app] advertiser_create_set sc=0x%04lX\r\n", (unsigned long)sc);
      }
      app_assert_status(sc);
      opendisplay_ble_on_boot(advertising_set_handle);
      break;

    // -------------------------------
    // This event indicates that a new connection was opened.
    case sl_bt_evt_connection_opened_id:
      opendisplay_ble_on_event(evt);
      break;

    case sl_bt_evt_connection_closed_id:
      opendisplay_ble_on_event(evt);
      break;

    ///////////////////////////////////////////////////////////////////////////
    // Add additional event handlers here as your application requires!      //
    ///////////////////////////////////////////////////////////////////////////

    // -------------------------------
    default:
      opendisplay_ble_on_event(evt);
      break;
  }
}
