idf_component_register(
    SRCS "modemSetup.cpp"
    INCLUDE_DIRS "include"
    REQUIRES walter-modem data
    PRIV_REQUIRES esp_timer
)