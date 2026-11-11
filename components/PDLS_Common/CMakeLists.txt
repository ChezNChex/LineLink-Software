idf_component_register(SRC_DIRS "src"
                       INCLUDE_DIRS "src"
                       REQUIRES arduino-esp32)

# Third-party Arduino library: keep its warnings visible but non-fatal
target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-error)
