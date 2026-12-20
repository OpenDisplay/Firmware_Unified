#include "od_sd_removal_latch.h"

#if OD_SD_TRANSACTION_GUARD
#include "od_hal_gpio.h"
#include "od_hal_time.h"
#include "od_log.h"
#include "opendisplay_structs.h"

namespace {
uint8_t s_pin = OD_PIN_UNUSED;
uint32_t s_generation;
uint32_t s_removed;
bool s_present_high;

void note_removal(void *)
{
    __atomic_store_n(&s_removed, 1u, __ATOMIC_RELEASE);
}
}

bool od_sd_guard_latch_pin_available(const FlashConfig &socket)
{
    const uint8_t pin = socket.card_detect_pin;
    const bool external = (socket.flags & OD_FLASH_FLAG_CD_EXT_PULL) != 0u;
    return pin != 0u && od_hal_gpio_input_irq_available(pin, !external);
}

bool od_sd_guard_latch_arm(const FlashConfig &socket, uint32_t &generation)
{
    generation = 0u;
    if (s_pin != OD_PIN_UNUSED || s_generation == UINT32_MAX ||
        !od_sd_guard_latch_pin_available(socket)) {
        return false;
    }

    const bool high = (socket.flags & OD_FLASH_FLAG_CD_ACTIVE_HIGH) != 0u;
    const bool external = (socket.flags & OD_FLASH_FLAG_CD_EXT_PULL) != 0u;
    __atomic_store_n(&s_removed, 0u, __ATOMIC_RELAXED);
    if (!od_hal_gpio_claim_input_irq(socket.card_detect_pin, !external && !high,
                                     !external && high, high ? OD_GPIO_EDGE_FALLING : OD_GPIO_EDGE_RISING,
                                     note_removal, nullptr)) {
        return false;
    }
    s_pin = socket.card_detect_pin;
    s_present_high = high;
    ++s_generation;
    if (!external) {
        od_hal_delay_us(50u);
    }
    if (!od_sd_guard_latch_current(s_generation)) {
        (void)od_sd_guard_latch_disarm();
        return false;
    }
    generation = s_generation;
    return true;
}

bool od_sd_guard_latch_current(uint32_t generation)
{
    if (s_pin == OD_PIN_UNUSED || generation == 0u || generation != s_generation ||
        __atomic_load_n(&s_removed, __ATOMIC_ACQUIRE) != 0u) {
        return false;
    }
    /* The edge is sufficient even if the sampled level has returned to present. */
    if ((od_hal_gpio_read(s_pin) != 0) != s_present_high) {
        __atomic_store_n(&s_removed, 1u, __ATOMIC_RELEASE);
    }
    return __atomic_load_n(&s_removed, __ATOMIC_ACQUIRE) == 0u;
}

bool od_sd_guard_latch_disarm()
{
    if (s_pin == OD_PIN_UNUSED) {
        return true;
    }
    __atomic_store_n(&s_removed, 1u, __ATOMIC_RELEASE);
    if (!od_hal_gpio_release_input_irq(s_pin)) {
        od_log_warn("SD: could not release detect IRQ on GPIO %u", s_pin);
        return false;
    }
    s_pin = OD_PIN_UNUSED;
    return true;
}
#endif
