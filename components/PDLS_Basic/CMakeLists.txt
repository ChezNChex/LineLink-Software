idf_component_register(SRC_DIRS "src"
                       INCLUDE_DIRS "src"
                       REQUIRES PDLS_Common)

# Third-party Arduino library: keep its warnings visible but non-fatal
target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-error)
