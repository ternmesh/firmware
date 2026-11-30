# The protocol's own reader and writer (include/tern/companion.h), so HELLO and INFO are built and
# read by the code that defines them rather than by hand.
idf_component_register(SRCS main.c
                       PRIV_INCLUDE_DIRS ${CMAKE_CURRENT_LIST_DIR}/../../../../../include
                       REQUIRES tern_node nvs_flash)
