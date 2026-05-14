#ifndef EXTI_H
#define EXTI_H

#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"

esp_err_t exti_init(QueueHandle_t key_event_queue);

#endif /* EXTI_H */
