# The port's own code, the node every port shares (ports/node), and the portable core from the top
# of the repository, compiled as one component. The core is listed file by file, as the top-level
# CMakeLists.txt lists it.
include(${CMAKE_CURRENT_LIST_DIR}/sources.cmake)
idf_component_register(
    SRCS ${TERN_NODE_SRCS}
    INCLUDE_DIRS ${TERN_NODE_INCLUDE_DIRS}
    PRIV_REQUIRES ${TERN_NODE_REQUIRES})

# A board with a colour panel draws the node's colour pages (ports/node/colour.h), with their fonts:
# only those boards, as the fonts are large and a classic ESP32's memory is short.
if(CONFIG_TERN_COLOUR_PANEL)
    target_sources(${COMPONENT_LIB} PRIVATE ${node}/colour.c ${node}/fonts.c)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE TERN_COLOUR=1)
endif()

# A board with a keyboard writes messages on it (docs/ui.md): only those boards, for the same reason.
if(CONFIG_TERN_KEYBOARD)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE TERN_KEYBOARD=1)
endif()
