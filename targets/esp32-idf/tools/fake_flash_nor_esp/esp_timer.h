#pragma once
using esp_timer_handle_t = void *;
struct esp_timer_create_args_t { void (*callback)(void *); const char *name; };
inline int esp_timer_create(const esp_timer_create_args_t *, esp_timer_handle_t *) { return ESP_FAIL; }
inline void esp_timer_start_once(esp_timer_handle_t, uint64_t) {}
inline void esp_timer_stop(esp_timer_handle_t) {}
inline int64_t now_us;
inline int64_t esp_timer_get_time() { return now_us; }
