idf_component_register(
    SRCS "display.cpp" "display_adapter.cpp"
    INCLUDE_DIRS "include"
    REQUIRES data                      # only for the temporary display_adapter
    PRIV_REQUIRES Pervasive_Wide_Large PDLS_Basic arduino-esp32 esp_timer
)
