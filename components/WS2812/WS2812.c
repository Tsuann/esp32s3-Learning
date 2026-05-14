#include <stdlib.h>
#include <string.h>
#include "driver/gpio.h"
#include "driver/rmt_encoder.h"
#include "driver/rmt_tx.h"
#include "esp_check.h"
#include "WS2812.h"

#define WS2812_GPIO_NUM GPIO_NUM_48
#define WS2812_RESOLUTION_HZ 10000000
#define WS2812_LED_NUM 1

static const char *TAG = "WS2812";

typedef struct {
    rmt_encoder_t base;
    rmt_encoder_t *bytes_encoder;
    rmt_encoder_t *copy_encoder;
    int state;
    rmt_symbol_word_t reset_code;
} ws2812_encoder_t;

static rmt_channel_handle_t s_led_channel;
static rmt_encoder_handle_t s_led_encoder;
static uint8_t s_pixels[WS2812_LED_NUM * 3];

RMT_ENCODER_FUNC_ATTR
static size_t ws2812_encode(rmt_encoder_t *encoder, rmt_channel_handle_t channel,
                            const void *data, size_t data_size, rmt_encode_state_t *ret_state)
{
    ws2812_encoder_t *ws2812_encoder = __containerof(encoder, ws2812_encoder_t, base);
    rmt_encode_state_t session_state = RMT_ENCODING_RESET;
    rmt_encode_state_t state = RMT_ENCODING_RESET;
    size_t encoded_symbols = 0;

    switch (ws2812_encoder->state) {
    case 0:
        encoded_symbols += ws2812_encoder->bytes_encoder->encode(ws2812_encoder->bytes_encoder,
                                                                  channel, data, data_size, &session_state);
        if (session_state & RMT_ENCODING_COMPLETE) {
            ws2812_encoder->state = 1;
        }
        if (session_state & RMT_ENCODING_MEM_FULL) {
            state |= RMT_ENCODING_MEM_FULL;
            goto out;
        }
        // fall through
    case 1:
        encoded_symbols += ws2812_encoder->copy_encoder->encode(ws2812_encoder->copy_encoder,
                                                                 channel, &ws2812_encoder->reset_code,
                                                                 sizeof(ws2812_encoder->reset_code), &session_state);
        if (session_state & RMT_ENCODING_COMPLETE) {
            ws2812_encoder->state = RMT_ENCODING_RESET;
            state |= RMT_ENCODING_COMPLETE;
        }
        if (session_state & RMT_ENCODING_MEM_FULL) {
            state |= RMT_ENCODING_MEM_FULL;
            goto out;
        }
    }

out:
    *ret_state = state;
    return encoded_symbols;
}

static esp_err_t ws2812_del_encoder(rmt_encoder_t *encoder)
{
    ws2812_encoder_t *ws2812_encoder = __containerof(encoder, ws2812_encoder_t, base);
    rmt_del_encoder(ws2812_encoder->bytes_encoder);
    rmt_del_encoder(ws2812_encoder->copy_encoder);
    free(ws2812_encoder);
    return ESP_OK;
}

RMT_ENCODER_FUNC_ATTR
static esp_err_t ws2812_reset_encoder(rmt_encoder_t *encoder)
{
    ws2812_encoder_t *ws2812_encoder = __containerof(encoder, ws2812_encoder_t, base);
    rmt_encoder_reset(ws2812_encoder->bytes_encoder);
    rmt_encoder_reset(ws2812_encoder->copy_encoder);
    ws2812_encoder->state = RMT_ENCODING_RESET;
    return ESP_OK;
}

static esp_err_t ws2812_new_encoder(uint32_t resolution_hz, rmt_encoder_handle_t *ret_encoder)
{
    esp_err_t ret = ESP_OK;
    ws2812_encoder_t *ws2812_encoder = NULL;

    ESP_GOTO_ON_FALSE(ret_encoder, ESP_ERR_INVALID_ARG, err, TAG, "invalid encoder argument");
    ws2812_encoder = rmt_alloc_encoder_mem(sizeof(ws2812_encoder_t));
    ESP_GOTO_ON_FALSE(ws2812_encoder, ESP_ERR_NO_MEM, err, TAG, "no memory for encoder");

    ws2812_encoder->base.encode = ws2812_encode;
    ws2812_encoder->base.del = ws2812_del_encoder;
    ws2812_encoder->base.reset = ws2812_reset_encoder;

    rmt_bytes_encoder_config_t bytes_encoder_config = {
        .bit0 = {
            .level0 = 1,
            .duration0 = 0.3 * resolution_hz / 1000000,
            .level1 = 0,
            .duration1 = 0.9 * resolution_hz / 1000000,
        },
        .bit1 = {
            .level0 = 1,
            .duration0 = 0.9 * resolution_hz / 1000000,
            .level1 = 0,
            .duration1 = 0.3 * resolution_hz / 1000000,
        },
        .flags.msb_first = 1,
    };
    ESP_GOTO_ON_ERROR(rmt_new_bytes_encoder(&bytes_encoder_config, &ws2812_encoder->bytes_encoder),
                      err, TAG, "create bytes encoder failed");

    rmt_copy_encoder_config_t copy_encoder_config = {};
    ESP_GOTO_ON_ERROR(rmt_new_copy_encoder(&copy_encoder_config, &ws2812_encoder->copy_encoder),
                      err, TAG, "create copy encoder failed");

    uint32_t reset_ticks = resolution_hz / 1000000 * 50 / 2;
    ws2812_encoder->reset_code = (rmt_symbol_word_t) {
        .level0 = 0,
        .duration0 = reset_ticks,
        .level1 = 0,
        .duration1 = reset_ticks,
    };

    *ret_encoder = &ws2812_encoder->base;
    return ESP_OK;

err:
    if (ws2812_encoder) {
        if (ws2812_encoder->bytes_encoder) {
            rmt_del_encoder(ws2812_encoder->bytes_encoder);
        }
        if (ws2812_encoder->copy_encoder) {
            rmt_del_encoder(ws2812_encoder->copy_encoder);
        }
        free(ws2812_encoder);
    }
    return ret;
}

esp_err_t ws2812_init(void)
{
    if (s_led_channel && s_led_encoder) {
        return ESP_OK;
    }

    rmt_tx_channel_config_t tx_config = {
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .gpio_num = WS2812_GPIO_NUM,
        .mem_block_symbols = 64,
        .resolution_hz = WS2812_RESOLUTION_HZ,
        .trans_queue_depth = 4,
        .flags.init_level = 0,
    };
    ESP_RETURN_ON_ERROR(rmt_new_tx_channel(&tx_config, &s_led_channel), TAG, "create RMT TX channel failed");
    ESP_RETURN_ON_ERROR(ws2812_new_encoder(WS2812_RESOLUTION_HZ, &s_led_encoder), TAG, "create WS2812 encoder failed");
    ESP_RETURN_ON_ERROR(rmt_enable(s_led_channel), TAG, "enable RMT channel failed");

    return ws2812_clear();
}

esp_err_t ws2812_set_color(ws2812_color_t color)
{
    ESP_RETURN_ON_FALSE(s_led_channel && s_led_encoder, ESP_ERR_INVALID_STATE, TAG, "WS2812 is not initialized");

    s_pixels[0] = color.green;
    s_pixels[1] = color.red;
    s_pixels[2] = color.blue;

    rmt_transmit_config_t tx_config = {
        .loop_count = 0,
        .flags.queue_nonblocking = 1,
    };

    esp_err_t ret = rmt_transmit(s_led_channel, s_led_encoder, s_pixels, sizeof(s_pixels), &tx_config);
    if (ret == ESP_OK) {
        ret = rmt_tx_wait_all_done(s_led_channel, 20);
    }
    return ret;
}

esp_err_t ws2812_clear(void)
{
    ws2812_color_t off = {0};
    return ws2812_set_color(off);
}
