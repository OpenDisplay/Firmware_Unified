/* od_hal_gpio for ESP-IDF. See od_hal_gpio.h.
 *
 * Lifted from compat/arduino_compat.h's pinMode/digitalWrite/digitalRead, unchanged in
 * behaviour including the validity guard and its reasoning.
 */

#include "od_hal_gpio.h"

#include "driver/gpio.h"
#include "freertos/FreeRTOS.h"
#include "od_esp_gpio_range.h"
#include "od_log.h"

#if defined(OD_SD_TRANSACTION_GUARD) && OD_SD_TRANSACTION_GUARD
#include <pthread.h>

#include "esp_ipc.h"
#include "esp_private/esp_gpio_reserve.h"
#include "hal/gpio_ll.h"

static pthread_mutex_t s_irq_lock = PTHREAD_MUTEX_INITIALIZER;
/* Button/touch registrations and the exclusive card-detect claim share this
 * registry. A service installed outside this HAL has no known pin owners. */
static uint64_t s_irq_registered;
static uint8_t s_exclusive_pin = OD_PIN_UNUSED;
static bool s_known_service;
#endif

/* Pin numbers reach here from host-written config packets, where 0xFF is the "unused"
 * sentinel. Most call sites filter it, but `1ULL << 255` is undefined behaviour and one
 * unguarded path is enough -- Arduino-ESP32's own pinMode validates with GPIO_IS_VALID_GPIO
 * for the same reason. Reject rather than trust the caller.
 *
 * Note this rejects OD_PIN_UNUSED for free: 0xFF is not a valid GPIO on any supported part. */
static inline bool od_pin_valid(uint8_t cfg)
{
    if (od_esp_gpio_is_memory(cfg)) {
        /* Reads and writes ask each time, so each pin is named once per boot. */
        static uint64_t s_named;
        const uint64_t pin = UINT64_C(1) << cfg;
        if ((s_named & pin) == 0u) {
            s_named |= pin;
            od_log_warn("GPIO %u is a flash or PSRAM line, ignored", (unsigned)cfg);
        }
        return false;
    }
    return cfg < GPIO_NUM_MAX && GPIO_IS_VALID_GPIO(cfg);
}

static inline bool legacy_pin_valid(uint8_t cfg)
{
#if defined(OD_SD_TRANSACTION_GUARD) && OD_SD_TRANSACTION_GUARD
    if (__atomic_load_n(&s_exclusive_pin, __ATOMIC_ACQUIRE) == cfg) {
        return false;
    }
#endif
    return od_pin_valid(cfg);
}

/* Light sleep cuts every pin off. One that is set up here keeps its state instead: outputs hold
 * panel power and LEDs, inputs their pull. An input without a pull may float, which costs current. */
static inline void keep_in_light_sleep(uint8_t cfg)
{
#if CONFIG_PM_SLP_DISABLE_GPIO
    gpio_sleep_sel_dis((gpio_num_t)cfg);
#else
    (void)cfg;
#endif
}

void od_hal_gpio_config_output(uint8_t cfg, bool initial_high)
{
    if (!legacy_pin_valid(cfg)) {
        return;
    }
    gpio_config_t io = {
        .pin_bit_mask = (1ULL << (uint32_t)cfg),
        .mode         = GPIO_MODE_OUTPUT,
        .pull_up_en   = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    gpio_config(&io);
    keep_in_light_sleep(cfg);
    gpio_set_level((gpio_num_t)cfg, initial_high ? 1 : 0);
}

void od_hal_gpio_config_input(uint8_t cfg, bool pull_up, bool pull_down)
{
    if (!legacy_pin_valid(cfg)) {
        return;
    }
    gpio_config_t io = {
        .pin_bit_mask = (1ULL << (uint32_t)cfg),
        .mode         = GPIO_MODE_INPUT,
        .pull_up_en   = pull_up ? GPIO_PULLUP_ENABLE : GPIO_PULLUP_DISABLE,
        /* Pull-up wins if a caller asks for both -- see the header. */
        .pull_down_en = (pull_down && !pull_up) ? GPIO_PULLDOWN_ENABLE : GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    gpio_config(&io);
    if (pull_up || pull_down) {
        keep_in_light_sleep(cfg);
    }
}

void od_hal_gpio_set_mode_output(uint8_t cfg)
{
    if (!legacy_pin_valid(cfg)) {
        return;
    }
    gpio_config_t io = {
        .pin_bit_mask = (1ULL << (uint32_t)cfg),
        .mode         = GPIO_MODE_OUTPUT,
        .pull_up_en   = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    /* No gpio_set_level(): gpio_config() does not touch the output latch, so the pad keeps
     * whatever it last held -- which is exactly what Arduino's pinMode(OUTPUT) did. */
    gpio_config(&io);
    keep_in_light_sleep(cfg);
}

void od_hal_gpio_write(uint8_t cfg, bool level_high)
{
    if (!legacy_pin_valid(cfg)) {
        return;
    }
    gpio_set_level((gpio_num_t)cfg, level_high ? 1 : 0);
}

bool od_hal_gpio_pin_valid(uint8_t cfg)
{
    return od_pin_valid(cfg);
}

int od_hal_gpio_read(uint8_t cfg)
{
    if (!od_pin_valid(cfg)) {
        return 0;
    }
    return gpio_get_level((gpio_num_t)cfg);
}

static bool s_service_attempted;

static void ensure_isr_service(void)
{
    if (!s_service_attempted) {
#if defined(OD_SD_TRANSACTION_GUARD) && OD_SD_TRANSACTION_GUARD
        s_known_service = gpio_install_isr_service(0) == ESP_OK;
#else
        gpio_install_isr_service(0);
#endif
        s_service_attempted = true;
    }
}

static gpio_int_type_t edge_to_idf(od_hal_gpio_edge_t edge)
{
    switch (edge) {
        case OD_GPIO_EDGE_RISING:  return GPIO_INTR_POSEDGE;
        case OD_GPIO_EDGE_FALLING: return GPIO_INTR_NEGEDGE;
        default:                   return GPIO_INTR_ANYEDGE;
    }
}

static inline bool lock_legacy_irq(uint8_t cfg)
{
    if (!od_pin_valid(cfg)) {
        return false;
    }
#if defined(OD_SD_TRANSACTION_GUARD) && OD_SD_TRANSACTION_GUARD
    if (pthread_mutex_lock(&s_irq_lock) != 0) {
        return false;
    }
    if (cfg == s_exclusive_pin) {
        pthread_mutex_unlock(&s_irq_lock);
        return false;
    }
#endif
    return true;
}

static inline void unlock_legacy_irq(void)
{
#if defined(OD_SD_TRANSACTION_GUARD) && OD_SD_TRANSACTION_GUARD
    pthread_mutex_unlock(&s_irq_lock);
#endif
}

int od_hal_gpio_config_irq(uint8_t cfg, od_hal_gpio_edge_t edge, od_hal_gpio_irq_fn handler)
{
    return od_hal_gpio_config_irq_arg(cfg, edge, (od_hal_gpio_irq_arg_fn)handler, NULL);
}

int od_hal_gpio_config_irq_arg(uint8_t cfg, od_hal_gpio_edge_t edge,
                               od_hal_gpio_irq_arg_fn handler, void *arg)
{
    if (handler == NULL || !lock_legacy_irq(cfg)) {
        return -1;
    }
    ensure_isr_service();
    gpio_set_intr_type((gpio_num_t)cfg, edge_to_idf(edge));
    /* Legacy button/touch reattach replaces its own handler. */
    gpio_isr_handler_remove((gpio_num_t)cfg);
    const bool added = gpio_isr_handler_add((gpio_num_t)cfg, handler, arg) == ESP_OK;
    if (added) {
        gpio_intr_enable((gpio_num_t)cfg);
    }
#if defined(OD_SD_TRANSACTION_GUARD) && OD_SD_TRANSACTION_GUARD
    if (added) {
        s_irq_registered |= UINT64_C(1) << cfg;
    }
#endif
    unlock_legacy_irq();
    return added ? 0 : -1;
}

void od_hal_gpio_irq_enable(uint8_t cfg)
{
    if (lock_legacy_irq(cfg)) {
        gpio_intr_enable((gpio_num_t)cfg);
        unlock_legacy_irq();
    }
}

void od_hal_gpio_irq_disable(uint8_t cfg)
{
    if (lock_legacy_irq(cfg)) {
        gpio_intr_disable((gpio_num_t)cfg);
        unlock_legacy_irq();
    }
}

#if defined(OD_SD_TRANSACTION_GUARD) && OD_SD_TRANSACTION_GUARD
#if !defined(CONFIG_FREERTOS_UNICORE)
static void irq_barrier(void *arg)
{
    (void)arg;
}
#endif

static bool drain_pin_irq(uint8_t cfg)
{
    if (gpio_intr_disable((gpio_num_t)cfg) != ESP_OK) {
        return false;
    }
#if !defined(CONFIG_FREERTOS_UNICORE)
    /* The service ISR can have captured its status on either CPU. Once the
     * mask is down, each IPC task runs after any such in-flight ISR. */
    for (uint32_t cpu = 0; cpu < CONFIG_FREERTOS_NUMBER_OF_CORES; ++cpu) {
        if (esp_ipc_call_blocking(cpu, irq_barrier, NULL) != ESP_OK) {
            return false;
        }
    }
#endif
    return true;
}

static void clear_pending(uint8_t cfg)
{
    if (cfg < 32u) {
        gpio_ll_clear_intr_status(GPIO_LL_GET_HW(0), UINT32_C(1) << cfg);
    } else {
        gpio_ll_clear_intr_status_high(GPIO_LL_GET_HW(0), UINT32_C(1) << (cfg - 32u));
    }
}

static bool input_irq_available(uint8_t cfg, bool needs_pull)
{
    if (!od_pin_valid(cfg) || (needs_pull && !GPIO_IS_VALID_OUTPUT_GPIO(cfg)) ||
        s_exclusive_pin != OD_PIN_UNUSED || (s_service_attempted && !s_known_service)) {
        return false;
    }
    const uint64_t pin = UINT64_C(1) << cfg;
    return (s_irq_registered & pin) == 0u && !esp_gpio_is_reserved(pin);
}

bool od_hal_gpio_input_irq_available(uint8_t cfg, bool needs_pull)
{
    if (pthread_mutex_lock(&s_irq_lock) != 0) {
        return false;
    }
    const bool available = input_irq_available(cfg, needs_pull);
    pthread_mutex_unlock(&s_irq_lock);
    return available;
}

bool od_hal_gpio_claim_input_irq(uint8_t cfg, bool pull_up, bool pull_down,
                                 od_hal_gpio_edge_t edge, od_hal_gpio_irq_arg_fn handler, void *arg)
{
    bool ok = false;
    if (pthread_mutex_lock(&s_irq_lock) != 0) {
        return false;
    }
    if (handler == NULL || (pull_up && pull_down) ||
        !input_irq_available(cfg, pull_up || pull_down)) {
        goto cleanup;
    }
    ensure_isr_service();
    if (!s_known_service) {
        goto cleanup;
    }

    const uint64_t pin = UINT64_C(1) << cfg;
    /* IDF returns the entire previous reservation mask. Only this pin can conflict. */
    if ((esp_gpio_reserve(pin) & pin) != 0u) {
        goto cleanup;
    }
    __atomic_store_n(&s_exclusive_pin, cfg, __ATOMIC_RELEASE);
    const gpio_config_t io = {
        .pin_bit_mask = pin,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = pull_up ? GPIO_PULLUP_ENABLE : GPIO_PULLUP_DISABLE,
        .pull_down_en = pull_down ? GPIO_PULLDOWN_ENABLE : GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    if (drain_pin_irq(cfg) && gpio_config(&io) == ESP_OK) {
        clear_pending(cfg);
        ok = gpio_set_intr_type((gpio_num_t)cfg, edge_to_idf(edge)) == ESP_OK &&
             gpio_isr_handler_add((gpio_num_t)cfg, handler, arg) == ESP_OK;
    }
    if (!ok) {
        esp_gpio_revoke(pin);
        __atomic_store_n(&s_exclusive_pin, OD_PIN_UNUSED, __ATOMIC_RELEASE);
    }

cleanup:
    pthread_mutex_unlock(&s_irq_lock);
    return ok;
}

bool od_hal_gpio_release_input_irq(uint8_t cfg)
{
    if (pthread_mutex_lock(&s_irq_lock) != 0) {
        return false;
    }
    const bool ok = cfg != OD_PIN_UNUSED && cfg == s_exclusive_pin && drain_pin_irq(cfg) &&
                    gpio_isr_handler_remove((gpio_num_t)cfg) == ESP_OK &&
                    gpio_set_intr_type((gpio_num_t)cfg, GPIO_INTR_DISABLE) == ESP_OK;
    if (ok) {
        clear_pending(cfg);
        esp_gpio_revoke(UINT64_C(1) << cfg);
        __atomic_store_n(&s_exclusive_pin, OD_PIN_UNUSED, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&s_irq_lock);
    return ok;
}
#endif

void od_hal_gpio_clear_irq(uint8_t cfg)
{
    if (!lock_legacy_irq(cfg)) {
        return;
    }
    gpio_intr_disable((gpio_num_t)cfg);
#if defined(OD_SD_TRANSACTION_GUARD) && OD_SD_TRANSACTION_GUARD
    if (gpio_isr_handler_remove((gpio_num_t)cfg) == ESP_OK) {
        s_irq_registered &= ~(UINT64_C(1) << cfg);
    }
#else
    gpio_isr_handler_remove((gpio_num_t)cfg);
#endif
    unlock_legacy_irq();
}

void od_hal_gpio_irq_lock(void)
{
    portDISABLE_INTERRUPTS();
}

void od_hal_gpio_irq_unlock(void)
{
    portENABLE_INTERRUPTS();
}
