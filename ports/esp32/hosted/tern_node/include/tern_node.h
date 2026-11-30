#ifndef TERN_NODE_H
#define TERN_NODE_H

/*
 * The node, hosted: run inside another firmware rather than as one.
 *
 * A device whose screen, keyboard and trackball belong to an application - a T-Deck running a
 * messaging app - can still be a Tern node. The application starts the node on a task of its own
 * and talks to it as a phone would, over the companion protocol (draft/companion.md), through an
 * in-memory link rather than Bluetooth or USB. In this build the node draws nothing, reads no
 * keys, and takes no action on a press of the board's button: those are the application's.
 *
 * Everything else is the node's as in its own firmware: the radio and the bus it is on, NVS (in
 * its own namespace, which a WIPE erases and nothing else), the USB console's companion stream,
 * and Bluetooth. A client's OFF or RESTART still turns off or restarts the whole chip - the node
 * cannot restart without the application around it. It offers no firmware update over the link:
 * an image of its own would replace the application's.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The longest frame either way, a companion frame's limit (TERN_COMPANION_MAX_FRAME). */
#define TERN_NODE_FRAME_MAX 180U

/*
 * Runs the node: its start-up, then its loop, forever. Call on a task of its own with at least
 * 12 KB of stack - a handshake's curve arithmetic needs it - which then belongs to the node. The
 * node expects the shared SPI bus may already be initialised by the application, and joins it.
 */
__attribute__((noreturn)) void tern_node_run(void);

/*
 * The application's link to the node.
 *
 * tern_node_link_open() connects. Until the node's loop has seen it, frames sent wait; the first
 * one should be HELLO, as on any link. `ready` is called on the node's task each time it queues
 * frames for the application - it should only wake the application (write an eventfd, give a
 * semaphore), never call back into the node. Opening twice replaces the first connection.
 *
 * tern_node_link_send() queues one frame for the node: 0, -EINVAL for a frame of no length or
 * past TERN_NODE_FRAME_MAX, -ENOTCONN when not open, or -EAGAIN when the queue to the node is full
 * - which a client that waits for each answer, as the protocol has it wait, does not see.
 *
 * tern_node_link_receive() takes the next frame from the node into `out`: its length, or 0 when
 * none is waiting. Frames arrive in order. The queue holds 128, enough for a SYNC's burst; if the
 * application stops taking them while it is full, the node waits 200 ms and then drops the frame
 * rather than stopping the radio, and the client syncs again as it would after any lost frame. A
 * frame longer than `cap` is taken and discarded, and reported as -EMSGSIZE.
 *
 * All three are for the application's tasks; none blocks.
 */
int tern_node_link_open(void (*ready)(void *ctx), void *ctx);
void tern_node_link_close(void);
int tern_node_link_send(const uint8_t *frame, size_t len);
int tern_node_link_receive(uint8_t *out, size_t cap);

#ifdef __cplusplus
}
#endif

#endif
