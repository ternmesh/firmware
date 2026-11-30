# The node as a component of another firmware (include/tern_node.h). Put this directory in the
# application's EXTRA_COMPONENT_DIRS and REQUIRES tern_node; the board is chosen in the
# application's sdkconfig as for the node's own firmware (CONFIG_TERN_BOARD_*), and its partition
# table needs the node's NVS partition (CONFIG_TERN_HOSTED_NVS_PARTITION).
#
# The same sources as the node's own firmware (../../main/sources.cmake), with app_main() left
# out, the application's link added, and TERN_HOSTED: no screen, keys or button for the node.
include(${CMAKE_CURRENT_LIST_DIR}/../../main/sources.cmake)
idf_component_register(
    SRCS ${TERN_NODE_SRCS} ${tern_port}/app_link.c
    INCLUDE_DIRS include
    PRIV_INCLUDE_DIRS ${TERN_NODE_INCLUDE_DIRS}
    PRIV_REQUIRES ${TERN_NODE_REQUIRES})
target_compile_definitions(${COMPONENT_LIB} PRIVATE TERN_HOSTED=1 TERN_LINK_APP=1)
