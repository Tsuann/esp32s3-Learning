#include <stdio.h>
#include "LED.h"

void led_init(void)
{
    esp_err_t err;
    gpio_config_t io_config = {
        .pin_bit_mask = (1ULL << GPIO_NUM_2), // Configure GPIO2
        .mode = GPIO_MODE_INPUT_OUTPUT,        // Enable input readback for toggling
        .pull_up_en = GPIO_PULLUP_DISABLE,     // Disable pull-up
        .pull_down_en = GPIO_PULLDOWN_DISABLE, // Disable pull-down
        .intr_type = GPIO_INTR_DISABLE         // Disable interrupt
    };
    err = gpio_config(&io_config);
    if(err != ESP_OK) {
        printf("GPIO configuration failed\n");
        return;
    }
}

void gpio_toggle(gpio_num_t gpio_num)
{
    int level = gpio_get_level(gpio_num); // Get current level
    gpio_set_level(gpio_num, !level); // Toggle the level
}
