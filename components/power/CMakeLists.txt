idf_component_register(
    SRCS "charger.cpp"
    INCLUDE_DIRS "include"
    REQUIRES data
    PRIV_REQUIRES esp_driver_gpio esp_rom esp_timer
)
