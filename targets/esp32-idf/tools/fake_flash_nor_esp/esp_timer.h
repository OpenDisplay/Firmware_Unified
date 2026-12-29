#pragma once
using esp_timer_handle_t = void *;
struct esp_timer_create_args_t { void (*callback)(void *); const char *name; };
inline int timer_result = ESP_OK;
inline unsigned timer_starts;
inline void (*timer_callback)(void *);
inline int esp_timer_create(const esp_timer_create_args_t *args, esp_timer_handle_t *out)
{
    if (timer_result != ESP_OK) return timer_result;
    timer_callback = args->callback;
    *out = &timer_callback;
    return ESP_OK;
}
inline int esp_timer_start_once(esp_timer_handle_t, uint64_t) { ++timer_starts; return timer_result; }
inline void esp_timer_stop(esp_timer_handle_t) {}
inline int64_t now_us;
inline int64_t esp_timer_get_time() { return now_us; }
