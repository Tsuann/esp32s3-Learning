idf_component_register(SRCS "main.c"
                    INCLUDE_DIRS "."
                    REQUIRES LED WS2812 esp_driver_gpio freertos)
