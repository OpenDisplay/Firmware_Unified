#ifndef OD_TLSR_SDK_H
#define OD_TLSR_SDK_H
#include <stdint.h>
typedef unsigned GPIO_PinTypeDef;
typedef unsigned GPIO_PullTypeDef;
enum { AS_GPIO, PM_PIN_UP_DOWN_FLOAT, PM_PIN_PULLUP_10K, PM_PIN_PULLDOWN_100K,
       PM_PIN_PULLUP_1M, GPIO_GROUPB = 256, GPIO_GROUPC = 512 };
#define gpio_set_func(p, f) ((void)(p))
void gpio_set_input_en(unsigned pin, unsigned on);
void gpio_set_output_en(unsigned pin, unsigned on);
#define gpio_setup_up_down_resistor(p, f) ((void)(f))
#define analog_read(r) 0
#define reg_gpio_ie(g) 0
#define wd_clear() ((void)0)
void gpio_write(unsigned pin, unsigned high);
int gpio_read(unsigned pin);
void sleep_us(uint32_t us);
#endif
