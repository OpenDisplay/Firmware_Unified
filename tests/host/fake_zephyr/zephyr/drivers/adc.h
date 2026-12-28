/* zephyr/drivers/adc.h -- host stand-in for single reads; the test supplies the samples. */
#ifndef OD_TEST_FAKE_ZEPHYR_ADC_H
#define OD_TEST_FAKE_ZEPHYR_ADC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct adc_dt_spec { int dev; uint8_t channel; };
struct adc_sequence { void *buffer; size_t buffer_size; };
#define ADC_DT_SPEC_GET_BY_IDX(node, idx) { 0, idx }

bool adc_is_ready_dt(const struct adc_dt_spec *spec);
int adc_channel_setup_dt(const struct adc_dt_spec *spec);
int adc_sequence_init_dt(const struct adc_dt_spec *spec, struct adc_sequence *seq);
int adc_read(int dev, const struct adc_sequence *seq);
int adc_raw_to_millivolts_dt(const struct adc_dt_spec *spec, int32_t *mv);

#endif
