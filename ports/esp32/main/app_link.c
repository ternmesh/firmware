/*
 * The hosted application's link to the node: two FreeRTOS queues, as Bluetooth's is one
 * (ble.c), because the application runs on a task of its own and node.c is only ever called
 * from the node's.
 *
 * To the node, a queue of events - open, a frame, close - drained by app_link_poll() in the
 * node's loop. To the application, a queue of frames filled by link_out() and taken by
 * tern_node_link_receive(), with the application's `ready` called after each so it can wake.
 *
 * The queue to the application is as deep as Bluetooth's ring (128) for the same reason: a SYNC
 * answers with a burst of frames from inside one link_receive(). If the application stops taking
 * them while the queue is full, the node waits up to APP_LINK_STALL_MS and then drops the frame
 * and counts it, rather than stopping the radio for a stalled reader; a client that missed a
 * frame finds out as any client does, and syncs again. Its storage is in PSRAM where the board
 * has it: 23 KB of internal RAM is the scarce kind.
 */
#include "app_link.h"

#include "platform.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "tern_node.h"

#define APP_LINK_IN_DEPTH 16
#define APP_LINK_OUT_DEPTH 128
#define APP_LINK_STALL_MS 200

_Static_assert(TERN_NODE_FRAME_MAX == TERN_COMPANION_MAX_FRAME,
               "tern_node.h's frame limit is the companion protocol's");

struct out_frame {
    uint8_t len;
    uint8_t frame[TERN_COMPANION_MAX_FRAME];
};

static QueueHandle_t to_node;
static QueueHandle_t to_app;
static void (*volatile ready_cb)(void *ctx);
static void *volatile ready_ctx;
static volatile bool open;
static unsigned dropped;

static QueueHandle_t make_queue(size_t depth, size_t size) {
    static StaticQueue_t control[2];
    static int made;
    uint8_t *storage = heap_caps_malloc(depth * size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (storage == NULL) {
        storage = heap_caps_malloc(depth * size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    if (storage == NULL || made >= 2) {
        return NULL;
    }
    return xQueueCreateStatic((UBaseType_t)depth, (UBaseType_t)size, storage, &control[made++]);
}

/* Both queues, once, on the first open. */
static bool queues(void) {
    if (to_node == NULL) {
        to_node = make_queue(APP_LINK_IN_DEPTH, sizeof(struct app_link_event));
    }
    if (to_app == NULL) {
        to_app = make_queue(APP_LINK_OUT_DEPTH, sizeof(struct out_frame));
    }
    return to_node != NULL && to_app != NULL;
}

/* ---- the application's side (tern_node.h) ---------------------------------------------------- */

int tern_node_link_open(void (*ready)(void *ctx), void *ctx) {
    if (!queues()) {
        return -ENOMEM;
    }
    ready_ctx = ctx;
    ready_cb = ready;
    static const struct app_link_event opened = {.kind = APP_LINK_OPEN};
    if (xQueueSend(to_node, &opened, portMAX_DELAY) != pdTRUE) {
        return -EIO;
    }
    open = true;
    return 0;
}

void tern_node_link_close(void) {
    if (!open) {
        return;
    }
    open = false;
    static const struct app_link_event closed = {.kind = APP_LINK_CLOSE};
    (void)xQueueSend(to_node, &closed, portMAX_DELAY);
    ready_cb = NULL;
}

int tern_node_link_send(const uint8_t *frame, size_t len) {
    if (frame == NULL || len == 0 || len > TERN_COMPANION_MAX_FRAME) {
        return -EINVAL;
    }
    if (!open) {
        return -ENOTCONN;
    }
    static struct app_link_event e; /* one sender: the application's link */
    e.kind = APP_LINK_FRAME;
    e.len = (uint8_t)len;
    memcpy(e.frame, frame, len);
    return xQueueSend(to_node, &e, 0) == pdTRUE ? 0 : -EAGAIN;
}

int tern_node_link_receive(uint8_t *out, size_t cap) {
    static struct out_frame f;
    if (to_app == NULL || xQueueReceive(to_app, &f, 0) != pdTRUE) {
        return 0;
    }
    if (out == NULL || f.len > cap) {
        return -EMSGSIZE;
    }
    memcpy(out, f.frame, f.len);
    return f.len;
}

/* ---- the node's side (app_link.h) ------------------------------------------------------------ */

bool app_link_poll(struct app_link_event *e) {
    return to_node != NULL && xQueueReceive(to_node, e, 0) == pdTRUE;
}

void app_link_out(const uint8_t *frame, size_t len) {
    if (!open || to_app == NULL || len == 0 || len > TERN_COMPANION_MAX_FRAME) {
        return;
    }
    static struct out_frame f;
    f.len = (uint8_t)len;
    memcpy(f.frame, frame, len);
    void (*ready)(void *) = ready_cb;
    if (xQueueSend(to_app, &f, 0) != pdTRUE) {
        /* Full: wake the application to drain it, give it a moment, then give up on this one. */
        if (ready != NULL) {
            ready(ready_ctx);
        }
        if (xQueueSend(to_app, &f, pdMS_TO_TICKS(APP_LINK_STALL_MS)) != pdTRUE) {
            printf("app: a frame for the application was dropped (%u so far): it is not reading\n",
                   ++dropped);
            return;
        }
    }
    if (ready != NULL) {
        ready(ready_ctx);
    }
}

/* ---- the node itself ------------------------------------------------------------------------- */

void tern_node_run(void) { node_main(); }
