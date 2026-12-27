#pragma once
using TaskHandle_t = void (*)(void *);
constexpr int pdPASS = 1, pdTRUE = 1, portMAX_DELAY = -1;
inline int xTaskCreate(TaskHandle_t task, const char *, int, void *, int, TaskHandle_t *out)
{
    *out = task;
    return pdPASS;
}

// Run one SMP task iteration synchronously per notification.
struct Waiting {};
inline bool notified;
inline void ulTaskNotifyTake(int, int)
{
    if (!notified) throw Waiting{};
    notified = false;
}
inline void xTaskNotifyGive(TaskHandle_t task)
{
    notified = true;
    try { task(nullptr); } catch (Waiting &) {}
}
