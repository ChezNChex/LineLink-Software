idf_component_register(SRCS "main.cpp"
                    INCLUDE_DIRS "."
                    REQUIRES rev3 internet display arduino-esp32 nvs_flash esp_app_format
                             esp_driver_gpio esp_timer esp_hw_support esp_hal_wdt soc esp_driver_i2s)
