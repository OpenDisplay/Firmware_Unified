#ifndef TEST_NORDIC_RECOVERY_NRF_QSPI_H
#define TEST_NORDIC_RECOVERY_NRF_QSPI_H

#include <stdint.h>

typedef struct {
    uint32_t ENABLE;
} NRF_QSPI_Type;

extern NRF_QSPI_Type fake_nrf_qspi;
#define NRF_QSPI (&fake_nrf_qspi)
#define QSPI_ENABLE_ENABLE_Pos 0u
#define QSPI_ENABLE_ENABLE_Disabled 0u

#endif
