idf_component_register(
    SRCS "bq25798.cpp" "ntc.cpp"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES esp_driver_gpio esp_timer esp_rom
)
