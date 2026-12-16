#include "od_partition_esp.h"

const esp_partition_t *od_partition_esp_raw(void)
{
    const auto *part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA,
                                                 ESP_PARTITION_SUBTYPE_ANY, "spiffs");
    if (part == nullptr || part->encrypted || part->address % 4096u != 0u ||
        part->size < 4096u || part->size % 4096u != 0u) {
        return nullptr;
    }
    return part;
}
