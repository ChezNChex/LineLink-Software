idf_component_register(
    SRCS "configStore.cpp"
         "sdLog.cpp"
    INCLUDE_DIRS "include"
    REQUIRES data
    PRIV_REQUIRES nvs_flash fatfs sdmmc esp_driver_sdmmc esp_driver_gpio
)
