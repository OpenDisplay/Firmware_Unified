#define OD_TLSR_SDK_H
#include <stdint.h>
enum { ADC_MISC_CHN = 1 << 2, ADC_RNS_CHN = 1 << 3 };
enum { ADC_RNS_MODE, ADC_NORMAL_MODE, SAR_ADC_RNG_MODE, CLOCLK_UPDATA };
void adc_init(void);
void adc_set_chn_enable_and_max_state_cnt(int channel, int count);
void adc_set_mode(int mode);
void RNG_Set(int source, int update);
void adc_power_on_sar_adc(int on);
void sleep_us(unsigned us);
uint16_t RNG_Read(void);
void aes_encrypt(uint8_t *key, uint8_t *in, uint8_t *out);
