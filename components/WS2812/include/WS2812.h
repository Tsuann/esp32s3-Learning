#ifndef WS2812_H
#define WS2812_H

#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint8_t red;
    uint8_t green;
    uint8_t blue;
} ws2812_color_t;

esp_err_t ws2812_init(void);
esp_err_t ws2812_set_color(ws2812_color_t color);
esp_err_t ws2812_clear(void);

#ifdef __cplusplus
}
#endif

#endif /* WS2812_H */
