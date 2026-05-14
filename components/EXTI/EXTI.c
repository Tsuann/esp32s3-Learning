#include "EXTI.h"

#include <stdint.h>

#include "driver/gpio.h"
#include "esp_check.h"

#define EXTI_KEY_GPIO GPIO_NUM_0

static QueueHandle_t s_key_event_queue = NULL;

static void IRAM_ATTR exti_isr_handler(void *arg)
{
    uint32_t gpio_num = (uint32_t)(uintptr_t)arg;
    BaseType_t higher_priority_task_woken = pdFALSE;

    if (s_key_event_queue != NULL) {
        xQueueSendFromISR(s_key_event_queue, &gpio_num, &higher_priority_task_woken);
    }

    if (higher_priority_task_woken == pdTRUE) {
        portYIELD_FROM_ISR();
    }
}

esp_err_t exti_init(QueueHandle_t key_event_queue)
{
    if (key_event_queue == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    s_key_event_queue = key_event_queue;

    gpio_config_t io_conf = {
        .intr_type = GPIO_INTR_NEGEDGE,
        .mode = GPIO_MODE_INPUT,
        .pin_bit_mask = (1ULL << EXTI_KEY_GPIO),
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&io_conf), "EXTI", "gpio_config failed");

    esp_err_t err = gpio_install_isr_service(0);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        return err;
    }

    ESP_RETURN_ON_ERROR(gpio_isr_handler_add(EXTI_KEY_GPIO, exti_isr_handler, (void *)(uintptr_t)EXTI_KEY_GPIO),
                        "EXTI", "gpio_isr_handler_add failed");

    return gpio_intr_enable(EXTI_KEY_GPIO);
}
