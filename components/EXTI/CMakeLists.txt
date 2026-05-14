idf_component_register(SRCS "EXTI.c"
                    INCLUDE_DIRS "include"
                    REQUIRES esp_driver_gpio freertos esp_common)
