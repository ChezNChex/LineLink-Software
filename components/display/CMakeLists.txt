idf_component_register(
    SRCS "display.cpp"
    INCLUDE_DIRS "include"
    REQUIRES data
    PRIV_REQUIRES Pervasive_Wide_Large PDLS_Basic arduino-esp32
)
