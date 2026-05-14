#include <stdio.h>
#include "driver/gpio.h"
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "EXTI.h"
#include "LED.h"
#include "WS2812.h"

static QueueHandle_t s_color_queue;
static QueueHandle_t s_key_event_queue;

static const ws2812_color_t s_colors[] = {
    {.red = 32, .green = 0, .blue = 0},
    {.red = 0, .green = 32, .blue = 0},
    {.red = 0, .green = 0, .blue = 32},
    {.red = 32, .green = 32, .blue = 0},
    {.red = 32, .green = 0, .blue = 32},
    {.red = 0, .green = 32, .blue = 32},
    {.red = 32, .green = 32, .blue = 32},
};

static void led_task(void *arg)
{
    (void)arg;
    TickType_t last_wake = xTaskGetTickCount();

    while (1) {
        gpio_toggle(GPIO_NUM_2);
        vTaskDelayUntil(&last_wake, pdMS_TO_TICKS(1000));
    }
}

static void key_task(void *arg)
{
    (void)arg;
    size_t color_index = 0;
    uint32_t key_gpio = 0;
    TickType_t last_press_tick = 0;

    while (1) {
        if (xQueueReceive(s_key_event_queue, &key_gpio, portMAX_DELAY) == pdTRUE) {
            (void)key_gpio;

            TickType_t now = xTaskGetTickCount();
            if ((now - last_press_tick) < pdMS_TO_TICKS(200)) {
                continue;
            }
            last_press_tick = now;

            color_index = (color_index + 1) % (sizeof(s_colors) / sizeof(s_colors[0]));
            xQueueOverwrite(s_color_queue, &s_colors[color_index]);
            printf("WS2812 color changed: %u\n", (unsigned int)color_index);
        }
    }
}

static void ws2812_task(void *arg)
{
    (void)arg;
    ws2812_color_t color = s_colors[0];

    ESP_ERROR_CHECK(ws2812_set_color(color));

    while (1) {
        if (xQueueReceive(s_color_queue, &color, portMAX_DELAY) == pdTRUE) {
            ESP_ERROR_CHECK(ws2812_set_color(color));
        }
    }
}

void app_main(void)
{
    led_init();
    ESP_ERROR_CHECK(ws2812_init());

    s_color_queue = xQueueCreate(1, sizeof(ws2812_color_t));
    ESP_ERROR_CHECK(s_color_queue ? ESP_OK : ESP_ERR_NO_MEM);

    s_key_event_queue = xQueueCreate(10, sizeof(uint32_t));
    ESP_ERROR_CHECK(s_key_event_queue ? ESP_OK : ESP_ERR_NO_MEM);
    ESP_ERROR_CHECK(exti_init(s_key_event_queue));

    xTaskCreate(led_task, "led_task", 2048, NULL, 5, NULL);
    xTaskCreate(key_task, "key_task", 2048, NULL, 6, NULL);
    xTaskCreate(ws2812_task, "ws2812_task", 4096, NULL, 5, NULL);
}
