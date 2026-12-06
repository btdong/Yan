idf_component_register(SRCS "cJSON/cJSON.c"
                            "cJSON/cJSON_Utils.c"
                    INCLUDE_DIRS "cJSON")

target_compile_definitions(${COMPONENT_LIB} PUBLIC
    CJSON_NESTING_LIMIT=${CONFIG_CJSON_NESTING_LIMIT}
    CJSON_CIRCULAR_LIMIT=${CONFIG_CJSON_CIRCULAR_LIMIT})

# esp-sr links its prebuilt libs with the literal string "-L <its own lib dir>"
# via target_link_libraries(${COMPONENT_TARGET} ...). That string is emitted in the
# same position as the -L flags, so the cjson entry is shadowed and the linker
# reports "cannot find -lcjson". Publish this directory as a library search path
# so -lcjson resolves regardless of link order.
target_link_directories(${COMPONENT_LIB} INTERFACE ${CMAKE_CURRENT_BINARY_DIR})
