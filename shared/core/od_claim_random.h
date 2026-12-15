#ifndef OD_CLAIM_RANDOM_H
#define OD_CLAIM_RANDOM_H

#include <stdbool.h>
#include <stdint.h>

/* Call once per transaction for six ASCII digits without a terminator, and
 * once per submission for a fresh big-endian P-256 private scalar. The caller
 * owns and must erase successful outputs. Failure clears the entire output. */
bool od_claim_random_digits(uint8_t digits[6]);
bool od_claim_random_scalar(uint8_t scalar[32]);

#endif
