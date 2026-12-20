#ifndef FAKE_ESP_APP_DESC_H
#define FAKE_ESP_APP_DESC_H

struct esp_app_desc_t {
    char version[32];
};
const esp_app_desc_t *esp_app_get_description(void);

#endif
