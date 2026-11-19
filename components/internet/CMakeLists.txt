idf_component_register(
    SRCS "modemSetup.cpp"
         "telemetry.cpp"
    INCLUDE_DIRS "include"
    REQUIRES data
    PRIV_REQUIRES walter-modem esp_timer esp_driver_uart esp_driver_gpio esp_rom esp_hw_support
)
