/*
 * A firmware that hosts a Tern node (tern_node.h): the node on a task of its own, and this
 * program as its application, connected over the in-memory link and speaking the companion
 * protocol as a phone would. What it checks is the link: that a HELLO goes in and the node's INFO
 * comes back on it, and that a frame the protocol cannot carry is refused.
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "tern/companion.h"
#include "tern_node.h"

static int checks;
static int failed;

static void check(int ok, const char *what) {
    ++checks;
    if (!ok) {
        ++failed;
        printf("FAIL %s\n", what);
    }
}

static void node_task(void *arg) {
    (void)arg;
    tern_node_run();
}

/* On the node's task: only a wake. */
static void ready(void *ctx) { xSemaphoreGive((SemaphoreHandle_t)ctx); }

void app_main(void) {
    /* The default NVS partition is the application's; NimBLE keeps the node's bonds there. */
    (void)nvs_flash_init();
    xTaskCreatePinnedToCore(node_task, "tern", 12288, NULL, 5, NULL, 0);

    SemaphoreHandle_t woken = xSemaphoreCreateBinary();
    check(tern_node_link_open(ready, woken) == 0, "the link opens");

    uint8_t frame[TERN_NODE_FRAME_MAX];
    struct tern_companion_msg hello = {
        .type = TERN_C_HELLO, .seq = 1, .version = TERN_COMPANION_VERSION};
    const size_t len = tern_companion_write(&hello, frame);
    check(len > 0 && tern_node_link_send(frame, len) == 0, "a HELLO goes to the node");

    /* The node starts its radio before it reads the link; INFO comes once it has. */
    bool answered = false;
    for (int waited = 0; waited < 30 && !answered; ++waited) {
        (void)xSemaphoreTake(woken, pdMS_TO_TICKS(500));
        int got;
        while ((got = tern_node_link_receive(frame, sizeof frame)) > 0) {
            struct tern_companion_msg m;
            if (tern_companion_read(&m, frame, (size_t)got) == TERN_C_READ_OK &&
                m.type == TERN_C_INFO && m.seq == 1) {
                answered = true;
                printf("tern hosted: INFO, version %u\n", m.version);
            }
        }
    }
    check(answered, "the node answers HELLO with INFO");

    static uint8_t too_long[TERN_NODE_FRAME_MAX + 1];
    check(tern_node_link_send(too_long, sizeof too_long) == -EINVAL, "a frame too long refuses");
    check(tern_node_link_send(frame, 0) == -EINVAL, "an empty frame refuses");

    /* Said again every few seconds: the S3's USB console drops what is printed before a host has
       the port open. */
    for (;;) {
        printf("tern hosted: %d checks, %d failed\n", checks, failed);
        vTaskDelay(pdMS_TO_TICKS(3000));
    }
}
