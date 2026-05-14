idf_component_register(SRCS "main.c"
                    INCLUDE_DIRS "."
                    REQUIRES LED EXTI WS2812 esp_driver_gpio freertos)
