/* od_hal_radio.c -- this target's implementation of shared/hal/od_hal_radio.h.
 *
 * One notify, and one liveness question. Everything about WHEN to send, in what order, and what to
 * do about a refusal belongs to od_txq; this file only knows how to hand bytes to the BT host.
 *
 * THE 200 ms INLINE RETRY IS GONE, and its removal is the point of binding this HAL rather than a
 * detail of it. The sender this replaces looped up to 200 times with a 1 ms sleep when
 * bt_gatt_notify() returned -ENOMEM, because a multi-chunk config read could outrun the TX pool
 * and there was nowhere to put a frame that could not go now. That loop ran on the MAIN THREAD --
 * the same thread that drives the display and feeds the watchdog -- so transport backpressure
 * became a main-thread stall of up to 200 ms per frame, and a config read could spend seconds
 * there. od_txq is the somewhere: RETRY leaves the frame at the head of the queue and the next
 * pass offers it again, so a busy pool costs a pass instead of a thread.
 *
 * That is also why RETRY must never be reported as ERROR. -ENOMEM is momentary pool exhaustion,
 * which under a PIPE upload is routine rather than exceptional; mapping it to ERROR would drop a
 * response every time the buffers filled.
 */

#include "od_hal_radio.h"

#include "opendisplay_ble.h"
#include "opendisplay_pipe.h"

#include "od_txq.h"

#include "opendisplay_protocol.h"
#include "od_ble_claim.h"
#include "od_claim_app.h"
#include "od_sec2_app.h"

#include <errno.h>
#include <stddef.h>
#include <zephyr/kernel.h>

/* NCS 3.3.1 allocates ATT notifications with K_NO_WAIT on the system
 * workqueue, K_FOREVER on main. The higher priority worker can preempt
 * submit. If it cannot run now, withdraw the offer before returning. */
BUILD_ASSERT(CONFIG_MP_MAX_NUM_CPUS == 1 && CONFIG_NUM_METAIRQ_PRIORITIES == 0 &&
             CONFIG_SYSTEM_WORKQUEUE_PRIORITY < CONFIG_MAIN_THREAD_PRIORITY);
BUILD_ASSERT(!IS_ENABLED(CONFIG_BT_EATT) && !IS_ENABLED(CONFIG_BT_GATT_NOTIFY_MULTIPLE));

struct offer {
  uint32_t tag;
  const uint8_t *frame;
  uint16_t len;
  od_radio_result_t result;
};
static struct offer *pending;

static od_radio_result_t notify(const struct offer *tx)
{
  if (tx->tag != od_pipe_conn_gen()) return OD_RADIO_GONE;
  const struct od_bc_controller *c = opendisplay_ble_reservation();
  const struct od_sec2_link link = od_sec2_app_link(tx->tag);
  if (c && c->challenge.phase != OD_BC_CLEANUP &&
      (!od_bc_holds_link(c, tx->tag, od_claim_app_link_id(true), od_claim_app_now_ms()) ||
       od_claim_app_teardown_pending() || link.notify < OD_BLE_CLAIM_NOTIFY_MIN ||
       link.write < OD_BLE_CLAIM_WRITE_MIN || link.mtu < OD_BLE_CLAIM_MTU_MIN))
    return OD_RADIO_ERROR;
  if (!link.notify) return OD_RADIO_RETRY;
  if (tx->len > link.mtu - 3) return OD_RADIO_ERROR;
  int rc = opendisplay_ble_pipe_notify(tx->frame, tx->len);
  if (rc == 0) return OD_RADIO_SENT;
  if (rc == -ENOMEM || rc == -EAGAIN) return OD_RADIO_RETRY;
  return rc == -ENOTCONN ? OD_RADIO_GONE : OD_RADIO_ERROR;
}

static void send_work(struct k_work *work)
{
  (void)work;
  /* Single CPU. Disconnect, CCC changes and withdrawal cannot interleave
   * with checking the generation and copying the value into the ATT PDU. */
  k_sched_lock();
  if (pending) {
    pending->result = notify(pending);
    pending = NULL;
  }
  k_sched_unlock();
}
static K_WORK_DEFINE(send_job, send_work);

bool od_claim_app_released(uint32_t tag)
{
  (void)tag;
  return true; /* bt_gatt_notify copies the whole value before returning. */
}

od_radio_result_t od_hal_radio_send(od_origin_t origin, uint32_t tag, const uint8_t *frame,
                                    uint16_t len)
{
  if (frame == NULL || len == 0u) {
    return OD_RADIO_ERROR;
  }
  if (origin != OD_ORIGIN_BLE) {
    /* This target has no LAN transport, so a LAN-origin frame is a routing bug rather than a
     * busy link. Never retried: retrying a permanent error turns the drain into a spin. */
    return OD_RADIO_ERROR;
  }
  if (!od_hal_radio_tag_is_live(origin, tag)) {
    return OD_RADIO_GONE;
  }
  struct offer tx = {tag, frame, len, OD_RADIO_RETRY};
  k_sched_lock();
  pending = &tx;
  k_sched_unlock();
  (void)k_work_submit(&send_job);
  k_sched_lock();
  pending = NULL;
  k_sched_unlock();
  return tx.result;
}

bool od_hal_radio_tag_is_live(od_origin_t origin, uint32_t tag)
{
  if (origin != OD_ORIGIN_BLE) {
    return false;
  }
  /* The connection GENERATION, not a handle: this target counts connections rather than packing an
   * owner word, but the property od_txq needs is the same -- a frame queued by a departed
   * connection must never be delivered to whoever came after it. */
  return tag == od_pipe_conn_gen();
}

/* IMPLEMENTED FOR shared/core/od_txq.h, and empty. od_txq.c logs the discard itself, keeping the
 * INFO level this target chose -- on a normal disconnect mid-upload it fires once per queued
 * frame -- with ESP32's origin/tag content. The connection generation this used to print is
 * od_pipe_conn_gen(), which the shared line has no way to reach; the reply's own tag is what
 * distinguishes a departed peer from an identity bug, and that is in the line. */
void od_txq_app_dropped(const od_reply_t *rp, uint16_t len, od_radio_result_t why)
{
  (void)rp;
  (void)len;
  (void)why;
}
