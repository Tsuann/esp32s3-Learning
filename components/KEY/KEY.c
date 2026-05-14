#include <stdio.h>
#include "driver/gpio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "KEY.h"


void key_init(void)
{
    esp_err_t err;
    gpio_config_t io_config = {
        .pin_bit_mask = (1ULL << GPIO_NUM_0), // Configure GPIO0
        .mode = GPIO_MODE_INPUT,               // Set as input
        .pull_up_en = GPIO_PULLUP_ENABLE,      // Enable pull-up
        .pull_down_en = GPIO_PULLDOWN_DISABLE, // Disable pull-down
        .intr_type = GPIO_INTR_DISABLE         // Disable interrupt
    };
    err = gpio_config(&io_config);
    if(err != ESP_OK) {
        printf("GPIO configuration failed\n");
        return;
    }
}

uint8_t key_scan(void)
{
    static int last_raw_level = 1;
    static int stable_level = 1;
    static uint8_t pressed_reported = 0;
    static TickType_t last_change_tick = 0;

    int raw_level = gpio_get_level(GPIO_NUM_0);
    TickType_t now = xTaskGetTickCount();

    if(raw_level != last_raw_level) {
        last_raw_level = raw_level;
        last_change_tick = now;
    }

    if((now - last_change_tick) >= pdMS_TO_TICKS(30) && stable_level != raw_level) {
        stable_level = raw_level;

        if(stable_level == 0 && !pressed_reported) {
            pressed_reported = 1;
            return 1;
        }

        if(stable_level == 1) {
            pressed_reported = 0;
        }
    }

    return 0; // Key is not pressed
}
