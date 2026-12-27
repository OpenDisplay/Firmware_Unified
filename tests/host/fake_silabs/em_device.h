#ifndef OD_TEST_FAKE_SILABS_DEVICE_H
#define OD_TEST_FAKE_SILABS_DEVICE_H

#include <stdint.h>

#define FLASH_PAGE_SIZE 8192u
#define MSC_STATUS_BUSY 1u
#define MSC_STATUS_PENDING 32u
#define CMU_CLKEN1_MSC (1u << 17)
typedef struct { uint32_t STATUS; } fake_msc_t;
typedef struct { uint32_t CLKEN1, CLKEN1_SET, CLKEN1_CLR; } fake_cmu_t;
extern fake_cmu_t fake_cmu;
fake_msc_t *fake_msc_sample(void);
#define MSC fake_msc_sample()
#define CMU (&fake_cmu)

void NVIC_SystemReset(void);

#endif /* OD_TEST_FAKE_SILABS_DEVICE_H */
