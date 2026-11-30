#ifndef NODE_APP_LINK_H
#define NODE_APP_LINK_H

/*
 * The node's side of the hosted application's link (hosted/tern_node/include/tern_node.h): what
 * node.c drains in its loop, as it drains Bluetooth's events (ble.h), and where link_out() sends
 * a frame for the application. Only in a hosted build (TERN_LINK_APP).
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "tern/companion.h"

enum app_link_event_kind {
    APP_LINK_OPEN,  /* the application connected */
    APP_LINK_FRAME, /* a frame it sent */
    APP_LINK_CLOSE, /* it went */
};

struct app_link_event {
    uint8_t kind;
    uint8_t len;
    uint8_t frame[TERN_COMPANION_MAX_FRAME];
};

/* The next event from the application, if one is waiting. On the node's task. */
bool app_link_poll(struct app_link_event *e);
/* A frame for the application, queued for it to take; it is woken. On the node's task. */
void app_link_out(const uint8_t *frame, size_t len);

#endif
