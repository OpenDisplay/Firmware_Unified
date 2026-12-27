#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SOC_ADC_CHANNEL_NUM(unit) 1
#define SOC_ADC_RTC_MAX_BITWIDTH 12

typedef int adc_unit_t;
typedef int adc_channel_t;
typedef int adc_atten_t;
enum { ADC_UNIT_1, ADC_ATTEN_DB_0, ADC_ATTEN_DB_12, ADC_BITWIDTH_DEFAULT };

typedef void *adc_oneshot_unit_handle_t;
typedef struct { adc_unit_t unit_id; } adc_oneshot_unit_init_cfg_t;
typedef struct { adc_atten_t atten; int bitwidth; } adc_oneshot_chan_cfg_t;

esp_err_t adc_oneshot_io_to_channel(int, adc_unit_t *, adc_channel_t *);
esp_err_t adc_oneshot_new_unit(const adc_oneshot_unit_init_cfg_t *, adc_oneshot_unit_handle_t *);
esp_err_t adc_oneshot_config_channel(adc_oneshot_unit_handle_t, adc_channel_t,
                                     const adc_oneshot_chan_cfg_t *);
esp_err_t adc_oneshot_read(adc_oneshot_unit_handle_t, adc_channel_t, int *);

#ifdef __cplusplus
}
#endif
