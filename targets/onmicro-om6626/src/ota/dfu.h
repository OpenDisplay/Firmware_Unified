#pragma once
#include <stdbool.h>
#include <stdint.h>

#define DFU_CMD_MAX (160u + 81u * 32u)

// Handle one control-point request; returns the response length written to rsp (<= 16).
unsigned dfu_control(const uint8_t *req, unsigned n, uint8_t *rsp);
// Append a packet to the open object. True when a receipt notification is due (PRN).
bool dfu_packet(const uint8_t *data, unsigned n);
// The receipt notification, the same body as a CALC_CRC response.
unsigned dfu_receipt(uint8_t *rsp);
// A transfer has started writing flash and not yet finished or failed.
bool dfu_busy(void);
// The boot record now points at the new image; reboot after the response is sent.
bool dfu_finished(void);
// A zero-length response is deferred. Poll once per scheduler turn.
unsigned dfu_poll(uint8_t *rsp);
bool dfu_pending(void);
void dfu_expire(void);
