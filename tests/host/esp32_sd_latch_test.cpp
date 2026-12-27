#include <array>
#include <cassert>
#include <cstring>

#include "driver/gpio.h"
#include "esp_ipc.h"
#include "esp_private/esp_gpio_reserve.h"
#include "hal/gpio_ll.h"
#include "od_hal_gpio.h"
#include "od_hal_time.h"
#include "od_sd_removal_latch.h"
#include "opendisplay_structs.h"

int fake_esp32_input_only_pin = -1;

namespace {
struct Pin {
    gpio_isr_t handler;
    void *arg;
    gpio_int_type_t edge;
    bool enabled;
    int level;
};
std::array<Pin, GPIO_NUM_MAX> pins;
uint64_t reserved;
uint64_t pending;
unsigned gpio_calls;
unsigned ipcs;
unsigned button_events;
unsigned settle_calls;
bool foreign_service;
bool fail_ipc;
bool fail_ipc_after_attach;
gpio_num_t in_flight = -1;
gpio_num_t trip_on_attach = -1;
constexpr uint8_t detect = 38u;
constexpr uint64_t detect_bit = UINT64_C(1) << detect;

void button(void *)
{
    ++button_events;
}

void set_level(gpio_num_t pin, int level)
{
    auto &p = pins[pin];
    const bool rising = p.level == 0 && level == 1;
    const bool falling = p.level == 1 && level == 0;
    p.level = level;
    if (p.enabled && ((p.edge == GPIO_INTR_NEGEDGE && falling) ||
                      (p.edge == GPIO_INTR_POSEDGE && rising))) {
        assert(p.handler != nullptr);
        p.handler(p.arg);
    }
}
}

extern "C" {

esp_err_t gpio_config(const gpio_config_t *config)
{
    ++gpio_calls;
    assert(config->pin_bit_mask != 0u);
    return ESP_OK;
}

esp_err_t gpio_install_isr_service(int)
{
    return foreign_service ? ESP_FAIL : ESP_OK;
}

esp_err_t gpio_set_intr_type(gpio_num_t pin, gpio_int_type_t type)
{
    ++gpio_calls;
    pins[pin].edge = type;
    return ESP_OK;
}

esp_err_t gpio_isr_handler_remove(gpio_num_t pin)
{
    ++gpio_calls;
    assert(pin != in_flight);
    pins[pin].handler = nullptr;
    pins[pin].enabled = false;
    return ESP_OK;
}

esp_err_t gpio_isr_handler_add(gpio_num_t pin, gpio_isr_t handler, void *arg)
{
    ++gpio_calls;
    pins[pin].handler = handler;
    pins[pin].arg = arg;
    pins[pin].enabled = true;
    if (pin == trip_on_attach) {
        handler(arg);
        fail_ipc = fail_ipc_after_attach;
    }
    return ESP_OK;
}

esp_err_t gpio_intr_enable(gpio_num_t pin)
{
    ++gpio_calls;
    pins[pin].enabled = true;
    return ESP_OK;
}

esp_err_t gpio_intr_disable(gpio_num_t pin)
{
    ++gpio_calls;
    pins[pin].enabled = false;
    return ESP_OK;
}

esp_err_t gpio_set_level(gpio_num_t pin, uint32_t level)
{
    ++gpio_calls;
    set_level(pin, static_cast<int>(level));
    return ESP_OK;
}

int gpio_get_level(gpio_num_t pin)
{
    ++gpio_calls;
    return pins[pin].level;
}

uint64_t esp_gpio_reserve(uint64_t mask)
{
    const uint64_t old = reserved;
    reserved |= mask;
    return old;
}

uint64_t esp_gpio_revoke(uint64_t mask)
{
    const uint64_t old = reserved;
    reserved &= ~mask;
    return old;
}

bool esp_gpio_is_reserved(uint64_t mask)
{
    return (reserved & mask) != 0u;
}

esp_err_t esp_ipc_call_blocking(uint32_t cpu, void (*function)(void *), void *arg)
{
    ++ipcs;
    if (fail_ipc) {
        return ESP_FAIL;
    }
    if (cpu == 1u && in_flight >= 0) {
        auto &p = pins[in_flight];
        assert(!p.enabled && p.handler != nullptr && (reserved & detect_bit) != 0u);
        p.handler(p.arg);
        in_flight = -1;
    }
    function(arg);
    return ESP_OK;
}

void gpio_ll_clear_intr_status(void *, uint32_t mask)
{
    pending &= ~static_cast<uint64_t>(mask);
}

void gpio_ll_clear_intr_status_high(void *, uint32_t mask)
{
    pending &= ~(static_cast<uint64_t>(mask) << 32u);
}

void od_hal_delay_us(uint32_t us)
{
    assert(us == 50u);
    ++settle_calls;
}

} // extern "C"

int main(int argc, char **argv)
{
    FlashConfig socket = {};
    socket.card_detect_pin = detect;
    socket.flags = OD_FLASH_FLAG_CD_ACTIVE_HIGH;
    pins[detect].level = 1;
    uint32_t generation = 1u;

    if (argc > 1 && std::strcmp(argv[1], "foreign-service") == 0) {
        foreign_service = true;
        assert(!od_sd_guard_latch_arm(socket, generation));
        assert(generation == 0u && gpio_calls == 0u && reserved == 0u);
        assert(!od_sd_guard_latch_pin_available(socket));
        return 0;
    }

    assert(!od_sd_guard_latch_current(generation));
    assert(od_hal_gpio_config_irq_arg(detect, OD_GPIO_EDGE_BOTH, button, nullptr) == 0);
    const unsigned before = gpio_calls;
    assert(!od_sd_guard_latch_pin_available(socket));
    assert(!od_sd_guard_latch_arm(socket, generation) && generation == 0u);
    assert(gpio_calls == before);
    pins[detect].handler(pins[detect].arg);
    assert(button_events == 1u);
    od_hal_gpio_clear_irq(detect);

    reserved = detect_bit;
    const unsigned before_reserved = gpio_calls;
    assert(!od_sd_guard_latch_arm(socket, generation));
    assert(gpio_calls == before_reserved);
    reserved = 0;
    fake_esp32_input_only_pin = detect;
    assert(!od_sd_guard_latch_pin_available(socket));
    socket.flags |= OD_FLASH_FLAG_CD_EXT_PULL;
    assert(od_sd_guard_latch_pin_available(socket));
    fake_esp32_input_only_pin = -1;

    assert(od_sd_guard_latch_arm(socket, generation) && generation != 0u);
    assert(ipcs == 2u && reserved == detect_bit && settle_calls == 0u);
    assert(pins[detect].edge == GPIO_INTR_NEGEDGE);
    assert(od_sd_guard_latch_current(generation));
    const unsigned before_takeover = gpio_calls;
    assert(od_hal_gpio_config_irq_arg(detect, OD_GPIO_EDGE_BOTH, button, nullptr) != 0);
    od_hal_gpio_clear_irq(detect);
    od_hal_gpio_irq_disable(detect);
    od_hal_gpio_config_input(detect, false, true);
    assert(gpio_calls == before_takeover && pins[detect].enabled);

    set_level(detect, 0);
    set_level(detect, 1);
    assert(!od_sd_guard_latch_current(generation));
    pending = detect_bit;
    in_flight = detect;
    fail_ipc = true;
    assert(!od_sd_guard_latch_disarm());
    assert(in_flight == detect && reserved == detect_bit && pins[detect].handler != nullptr);
    uint32_t rejected = 99u;
    assert(!od_sd_guard_latch_arm(socket, rejected) && rejected == 0u);
    fail_ipc = false;
    assert(od_sd_guard_latch_disarm() && od_sd_guard_latch_disarm());
    assert(in_flight == -1 && reserved == 0u && pending == 0u && pins[detect].handler == nullptr);

    trip_on_attach = detect;
    assert(!od_sd_guard_latch_arm(socket, rejected) && !od_sd_guard_latch_current(rejected));
    assert(pins[detect].handler == nullptr && reserved == 0u);
    fail_ipc_after_attach = true;
    assert(!od_sd_guard_latch_arm(socket, rejected) && rejected == 0u);
    assert(reserved == detect_bit && !od_sd_guard_latch_disarm());
    fail_ipc = fail_ipc_after_attach = false;
    assert(od_sd_guard_latch_disarm() && reserved == 0u);
    trip_on_attach = -1;
    socket.flags = 0u;
    pins[detect].level = 0;
    uint32_t rearmed = 0u;
    assert(od_sd_guard_latch_arm(socket, rearmed) && rearmed != generation && settle_calls == 1u);
    assert(pins[detect].edge == GPIO_INTR_POSEDGE);
    assert(!od_sd_guard_latch_current(generation) && od_sd_guard_latch_current(rearmed));
    pins[detect].level = 1;
    assert(!od_sd_guard_latch_current(rearmed));
    pins[detect].level = 0;
    assert(!od_sd_guard_latch_current(rearmed));
    assert(od_sd_guard_latch_disarm());

    const uint64_t unrelated = UINT64_C(1) << 19;
    reserved = unrelated;
    assert(od_sd_guard_latch_arm(socket, generation));
    assert(reserved == (unrelated | detect_bit));
    assert(od_sd_guard_latch_disarm() && reserved == unrelated);
}
