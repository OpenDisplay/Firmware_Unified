/* opendisplay_pipe.c -- BLE transport and the main-thread pump. NOT a command subsystem.
 *
 * What is left here is what only this file can own: the GATT write callback, the connection
 * generation that is this target's frame identity, the deferred-close flag, and the bounded pump
 * that drives shared dispatch. The commands moved out to od_cmd_{device,config,direct,nfc}.c and
 * the shared transfer machine.
 */

#include "od_spi_raw_app.h"
#include "opendisplay_pipe.h"
#include "opendisplay_ble.h"
#include "opendisplay_buzzer.h"
#include "opendisplay_led.h"

#ifdef CONFIG_OD_CARRIER_NOR
#include "od_carrier_nor.h"
#endif
#include "od_ble_claim.h"
#include "od_claim_app.h"
#include "od_cmd_config.h"
#include "od_config_read.h"
#include "od_core.h"
#include "od_flash_app.h"
#include "od_dispatch.h"
#include "od_log.h"
#include "od_store_inventory_app.h"
#include "od_rxq.h"
#include "od_sec2.h"
#include "od_span.h"

#include <zephyr/kernel.h>

/* Bumped on every close. A frame carries the generation that produced it, so both queues can
 * discard work belonging to a connection that has gone. Never 0: od_store_direct_link() treats a
 * zero tag as no link, so the first connection after boot starts at 1. */
static atomic_t s_conn_gen = 1;
/* Raised by the BT RX thread on disconnect; the cleanup it triggers runs on main, because tearing
 * down the display and the session from a stack callback is what starved ATT in the first place. */
static atomic_t s_close_pending;
static bool s_revoked;

uint32_t od_pipe_conn_gen(void)
{
  return (uint32_t)atomic_get(&s_conn_gen);
}

/*
 * GATT writes arrive on the BT RX thread. Commands (EPD init/refresh waits,
 * CCM crypto) must not run there: they starve ATT and break service discovery
 * on reconnect. Writes are queued here and drained on the main thread.
 */

/* BT RX thread: copy into the queue only, no command processing here. */
bool opendisplay_pipe_on_write(const uint8_t *data, uint16_t len, uint32_t tag)
{
  /* The connection generation IS the frame's identity, and it travels with the frame rather than
   * being re-read at dispatch: a frame queued by a closed connection must not run against whoever
   * inherited the link. Same role as ESP32's packed owner word. */
  return tag == od_pipe_conn_gen() && od_rxq_push(data, len, tag);
}

void opendisplay_pipe_on_notify_changed(bool enabled)
{
  od_log_info("pipe notifications %s", enabled ? "on" : "off");
}

/* BT RX thread: mark only; cleanup (EPD abort etc.) runs on the main thread. */
void opendisplay_pipe_on_connection_closed(void)
{
  atomic_inc(&s_conn_gen);
  if (atomic_get(&s_conn_gen) == 0) {
    atomic_set(&s_conn_gen, 1);
  }
  atomic_set(&s_close_pending, 1);
}

/* Main thread: run deferred cleanup and process queued writes. */
static bool rx_tag_is_live(uint32_t tag, void *context)
{
  (void)context;
  return tag == (uint32_t)atomic_get(&s_conn_gen);
}

/* IMPLEMENTED FOR shared/core/od_cmd.h. Applies od_frame_policy() with this target's scoping.
 *
 * Nordic has NO auth-abuse drop -- that is ESP32's CONNECTION_POLICY mechanism -- and a SEC2
 * session's lifetime is absolute, so only the link's idle clock is stamped here. */
void od_core_frame_done(const od_reply_t *rp, od_frame_outcome_t outcome)
{
  if (od_frame_policy(outcome).stamp_activity && rp->tag == od_pipe_conn_gen()) {
    opendisplay_ble_stamp_activity();
  }
}

/* The main-thread pump. The ORDER is the design, and each step is here because leaving it out is
 * silent rather than loud:
 *
 *   1. deferred disconnect cleanup      -- before anything reads session or transfer state
 *   2. TX progress                      -- free capacity BEFORE dispatch needs to reserve it
 *   3. config-read producer             -- one chunk per available slot; without it a read stops
 *                                          after chunk 0 and stays active forever, deferring every
 *                                          later config write behind it
 *   4. stale discard + identity recheck -- a frame must not run on an identity that has gone
 *   5. shared dispatch                  -- validate, gate, decrypt, handler
 *   6. outcome policy
 *   7. RX consumption, EXCEPT DEFERRED  -- which stays at the head, byte-identical
 *   8. TX progress again                -- so a reply queued by this pass leaves in this pass
 *
 * 2 before 5 is the one that is not obvious: dispatch reserves capacity before it decrypts, so
 * draining first is what stops a frame being decrypted -- advancing the replay window -- and only
 * then discovering there is no room to answer it. A frame deferred after decrypt is a REPLAY when
 * it is re-offered, and the window refuses it the second time. */
void opendisplay_pipe_process(void)
{
  uint8_t drained;

  if (atomic_cas(&s_close_pending, 1, 0)) {
#if OD_CAP_IMGSTORE
    od_cmd_flash_drop_closed_ble_arm(od_pipe_conn_gen());
#endif
    od_core_reset();
    od_cmd_config_reset();
#if OD_CAP_SPI_RAW
    /* A raw session is not a transfer, so od_core_reset() does not end it. The protocol says a
     * disconnect force-closes it. */
    opendisplay_display_spi_raw_close();
#endif
#ifdef CONFIG_OD_CARRIER_NOR
    /* Here on the loop rather than in the disconnect callback: a stored-image draw holds its
     * carrier session only inside one loop pass, so it is never cut by a link it does not
     * belong to. A session the link left open is closed by the next service pass. */
    od_carrier_nor_request_abort();
#endif
  }

  /* BOUNDED, and the bound is not defensive tidiness. A central issuing write-without-response can
   * refill the SPSC ring as fast as this drains it, and an unbounded loop then never returns to the
   * LED, buzzer, input and watchdog work the main thread also owns -- a peer could hold the thread
   * indefinitely with valid traffic. One ring's worth per pass is enough for a full PIPE window
   * plus its END, which is the deepest legitimate burst; anything beyond that is the next pass's. */
  for (drained = 0u; drained < OD_RXQ_SLOTS; ++drained) {
    od_rxq_item_t *item;
    od_reply_t rp;
    od_frame_outcome_t outcome;

    (void)od_txq_process();
    (void)od_config_read_pump();

    (void)od_rxq_discard_stale(rx_tag_is_live, NULL);
    item = od_rxq_peek();
    if (item == NULL || atomic_get(&s_close_pending)) {
      break;
    }
    /* Close can advance the generation after the shared helper accepted this head. Recheck at the
     * handler boundary; the next iteration consumes it under the new generation. */
    if (!rx_tag_is_live(item->tag, NULL)) {
      /* Consumed here rather than left for the next iteration's discard: `continue` alone would
       * re-peek the same head, and if the generation moved again between the two calls the loop
       * would spin without progress. The frame is dead either way. */
      od_rxq_consume();
      continue;
    }

    /* The tag is the frame's OWN generation, from its slot rather than a re-read of s_conn_gen: a
     * frame must be answered on the identity that sent it, not on whatever the link has become. */
    rp.origin = OD_ORIGIN_BLE;
    rp.tag = item->tag;
    s_revoked = false;
    outcome = od_dispatch_frame(&rp, od_span_make(item->data, item->len));
    od_core_frame_done(&rp, outcome);
    /* Revocation consumed the current slot. A new write can already own the next one. */
    if (s_revoked) break;
    /* The unknown-opcode line, kept where both the bytes and the verdict are visible. The opcode
     * map is shared now and shared/ cannot log; this is the one place that has the frame and the
     * dispatcher's conclusion at the same time. */
    if (outcome == OD_FRAME_UNKNOWN_OPCODE && item->len >= 2u) {
      od_log_info("unknown cmd 0x%04X",
                  (unsigned)(((uint16_t)item->data[0] << 8) | item->data[1]));
    }

    if (!od_frame_policy(outcome).consume_rx) {
      /* DEFERRED: not consumed, re-offered unchanged. Stop the drain too -- the head has not moved,
       * so another pass this tick would reach the same answer. What cleared it is TX capacity or a
       * finishing config read, and both advance at the top of the next pass. */
      break;
    }
    od_rxq_consume();
  }

  /* Route queued interleaving before advancing an outstanding claim reply.
   * A silent link and a full RX ring both get one step per main-loop pass. */
  od_sec2_pump();
  (void)od_txq_process();
}

static const struct od_bc_controller *s_claim_reservation;

const struct od_bc_controller *opendisplay_ble_reservation(void)
{
  return s_claim_reservation;
}

bool opendisplay_ble_claim_reserved(void)
{
  return s_claim_reservation != NULL;
}

void od_claim_app_reserve(const struct od_bc_controller *controller)
{
  if (!controller && s_claim_reservation) {
    /* Also after a claim that failed: it leaves its host connected. */
    od_claim_app_rebase(s_claim_reservation->owner.instance, od_claim_app_now_ms());
  }
  s_claim_reservation = controller;
  if (controller) {
    /* Only the loop starts effects. Both stops are synchronous and the
     * unscoped LED stop cannot fail an instance check. */
    (void)opendisplay_led_stop(0u, false);
    opendisplay_buzzer_stop();
  }
}

bool od_claim_app_reserved(const struct od_bc_controller *controller)
{
  return s_claim_reservation == controller;
}

void od_claim_app_revoke(void)
{
  s_revoked = true;
  (void)od_rxq_reset();
  od_core_revoke_producers();
#if OD_CAP_STORE_INVENTORY
  od_store_inventory_invalidate_bindings();
#endif
  od_cmd_config_reset();
#if OD_CAP_IMGSTORE
  const od_reply_t owner = { OD_ORIGIN_BLE, od_pipe_conn_gen() };
  od_cmd_flash_clear_arm(&owner);
#endif
#if OD_CAP_SPI_RAW
  opendisplay_display_spi_raw_close();
#endif
}
