#ifndef OD_DATA_BUS_ESP_H
#define OD_DATA_BUS_ESP_H

#include "od_esp_gpio_range.h"
#include "opendisplay_structs.h"

inline bool dataBusUsable(const DataBus &bus)
{
    return bus.bus_type == OD_BUS_TYPE_I2C && od_esp_gpio_in_range(bus.pin_1) &&
           od_esp_gpio_in_range(bus.pin_2);
}

#endif
