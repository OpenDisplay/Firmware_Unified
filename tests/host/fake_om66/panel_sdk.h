/* panel_sdk.h -- host stand-in for the pins od_om66_display.c drives, next to the BLE stack of
 * omble.h. A suite force-includes it, so the two take the place of od_om66_sdk.h. */
#ifndef OD_TEST_FAKE_OM66_PANEL_SDK_H
#define OD_TEST_FAKE_OM66_PANEL_SDK_H

#include "omble.h"

typedef struct { uint32_t DATA, OUTENSET, OUTENCLR, MASK_0_7[0x400]; } fake_gpio_t;
extern fake_gpio_t fake_gpio;
#define OM_GPIO0 (&fake_gpio)

typedef enum {
    PMU_PIN_MODE_PP, PMU_PIN_MODE_PU, PMU_PIN_MODE_PD, PMU_PIN_MODE_FLOAT
} pmu_pin_mode_t;
enum { PINMUX_GPIO_MODE_CFG, PMU_PIN_DRIVER_CURRENT_NORMAL };
typedef struct {
    uint8_t pin;
    struct { uint8_t func; } mux;
    pmu_pin_mode_t mode;
    uint8_t driver_current;
} pin_config_t;
void drv_pin_init(const pin_config_t *config, uint32_t count);

#endif
