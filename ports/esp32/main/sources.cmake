# The node's sources, for the two components that compile them: main/ (the node as a firmware of
# its own) and hosted/tern_node/ (the node inside another firmware, tern_node.h). One list, so the
# two cannot drift.
set(tern_port ${CMAKE_CURRENT_LIST_DIR})
set(root ${CMAKE_CURRENT_LIST_DIR}/../../..)
set(node ${root}/ports/node)
set(TERN_NODE_SRCS
        ${tern_port}/platform.c
        ${tern_port}/ble.c
        ${tern_port}/board.c
        ${tern_port}/boards.c
        ${node}/node.c
        ${node}/link.c
        ${node}/demo.c
        ${node}/display.c
        ${node}/epd.c
        ${node}/status.c
        ${node}/ui.c
        ${node}/scene.c
        ${node}/qr.c
        ${node}/power.c
        ${node}/axp.c
        ${node}/crumb.c
        ${node}/doze.c
        ${root}/src/address.c
        ${root}/src/airtime.c
        ${root}/src/aes.c
        ${root}/src/card.c
        ${root}/src/ccm.c
        ${root}/src/companion.c
        ${root}/src/manage.c
        ${root}/src/contact.c
        ${root}/src/duty.c
        ${root}/src/fe25519.c
        ${root}/src/flood.c
        ${root}/src/forward.c
        ${root}/src/group.c
        ${root}/src/listen.c
        ${root}/src/hkdf.c
        ${root}/src/lora.c
        ${root}/src/nmea.c
        ${root}/src/position.c
        ${root}/src/radio.c
        ${root}/src/region.c
        ${root}/src/release.c
        ${root}/src/route.c
        ${root}/src/route_id.c
        ${root}/src/sha256.c
        ${root}/src/sha512.c
        ${root}/src/share.c
        ${root}/src/sx126x.c
        ${root}/src/sx127x.c
        ${root}/src/unicast.c
        ${root}/src/x25519.c
)
set(TERN_NODE_INCLUDE_DIRS ${tern_port} ${node} ${root}/include)
set(TERN_NODE_REQUIRES bootloader_support bt esp_adc esp_driver_gpio esp_driver_i2c esp_hw_support
    esp_driver_spi esp_driver_uart esp_driver_usb_serial_jtag esp_timer app_update nvs_flash)
