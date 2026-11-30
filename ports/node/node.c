/* The node: boards make first contact and send each other secured unicast frames,
 * which follow routes: each is handed to the forwarder (tern/forward.h), sent to the next hop its
 * route gives, sent again if nothing is heard of it, and acknowledged by the board it is for. A
 * board built as a relay passes other boards' frames on.
 *
 * Over the USB serial port (115200 baud where it is a UART) it takes these commands:
 *
 *   contact <address>        make first contact with the board whose address that is (its
 *                            'status' shows it)
 *   accept                   for two minutes, let a board that is not yet a peer make contact
 *   peers                    list the boards this one has a session with, by number
 *   to <number>              choose the peer 'send' and the button send to
 *   send <text>              send a message to that peer: the one last made contact with,
 *                            written to or heard from, unless 'to' chose another
 *   drop <number>            end the session with a peer, and forget it
 *   groups                   list the groups this board holds, and the invites it has had
 *   group new <name>         make a group
 *   group invite <number>    invite the peer 'send' sends to, to that group
 *   group join <id>          take the group an invite was to
 *   group send <number> <text>   write to a group
 *   group leave <number>     leave one
 *   status                   show this board's address, its sessions and the radio settings
 *   selftest                 run a handshake between two nodes in memory, and time it
 *
 * and, for measuring on a bench what one radio hears of another (see README.md):
 *
 *   bench on|off             stop routing and first contact, and count what the radio receives
 *   sync <hex>               the sync word, in its one-byte form
 *   power <dBm>              the power frames are sent at
 *   freq <Hz>, sf <n>, bw <Hz>   the channel and modulation, within the region's band
 *   beacon <count> <ms>      send so many test frames, so far apart
 *   counts [reset]           what has been sent and received since the last reset
 *
 * The same port speaks the companion protocol (draft/companion.md in ternmesh/spec), for a phone or
 * a computer to drive the board: its frames are told from typed text byte by byte, and are
 * answered by link.c. A message a client sends, and one sent with 'send', waits in the link's
 * list until this loop seals it and hands it to the forwarder.
 *
 * Pressing PRG shows the screen's next main page (ui.h): Home, Messages, Nearby, My code and More.
 * Holding it for a second acts on the page shown: on Messages it shows the one before, on Nearby
 * the next nodes, and on More it opens a menu of the rest, where a press moves to the next choice
 * and a hold opens it: Air, Groups, This node, Phones and Erase. On Groups a hold shows a group's
 * join code and then the next group, and on Phones and Erase it asks to be sure, then forgets every
 * paired phone or erases the board; a press there goes back to the menu. 'screen bench on' adds
 * the bench screen's pages (status.h) after More, where holding PRG sends a ping, and a board that
 * receives a ping answers with a pong saying how well it heard it. (With no screen, a press sends a
 * ping.) The LED lights while a frame is on the air or has just arrived, and blinks while a message
 * is unread.
 *
 * Everything runs in one loop: the core never runs in interrupt context, so the loop polls the
 * radio, the serial port, the button and the screen in turn. */

#include <ctype.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ble.h"
#if TERN_LINK_APP
#include "app_link.h"
#endif
#include "board.h"
#include "crumb.h"
#include "demo.h"
#include "display.h"
#include "doze.h"
#include "link.h"
#include "platform.h"
#include "power.h"
#include "release_keys.h"
#include "status.h"
#include "tern/airtime.h"
#include "tern/card.h"
#include "tern/companion.h"
#include "tern/duty.h"
#include "tern/err.h"
#include "tern/flood.h"
#include "tern/forward.h"
#include "tern/group.h"
#include "tern/lora.h"
#include "tern/manage.h"
#include "tern/nmea.h"
#include "tern/position.h"
#include "tern/radio.h"
#include "tern/region.h"
#include "tern/route.h"
#include "tern/share.h"
#include "tern/sleep.h"
#include "ui.h"
#if TERN_COLOUR
#include "colour.h"
#endif

#define CONSOLE_LINE 300
#define LED_MS 150
#define UNREAD_BLINK_MS 100  /* while a message is unread, the LED blinks this long */
#define UNREAD_EVERY_MS 4000 /* this often */
#if CONFIG_TERN_UNREAD_LED   /* a bool Kconfig leaves undefined when it is off */
#define UNREAD_LED true
#else
#define UNREAD_LED false
#endif
#define ACCEPT_S 120
/* 11 kB with heard_snr. In the simulator's thousand nodes, each heard by hundreds, 64 left relays
 * starved of routes whenever a link went down, and delivered 83% of unicasts on EU868's settings
 * and 92% on US915's; 128 delivered 94% and 96%, and 255 no more. */
#define NEIGHBOURS 128
/* A relay's table is how large a network it can carry: RELAY_PLACES, 1024, in the specification's
 * routing draft, at 48 bytes each. Every port's builds set it; 128 is for a build that does not. */
#ifdef CONFIG_TERN_DESTINATIONS
#define DESTINATIONS CONFIG_TERN_DESTINATIONS
#else
#define DESTINATIONS 128
#endif
#define FORWARD_SLOTS 8 /* frames in hand at once, this board's and those it passes on: 2.4 kB */
#define PENDING 4       /* of them, this board's own messages not yet acknowledged */
#define TX_MIN_DBM board_power_min() /* the least this board puts into its antenna */
#define POWER_UNSET INT8_MIN
/* Saved by a build that does not send at the most by itself, once a client asks for the most
 * (companion SET 3 of -128): a power no radio sends at. A build that does keeps POWER_UNSET. */
#define POWER_MOST (INT8_MIN + 1)
#define SCREEN_MS 500 /* how often the bench screen is drawn again */
#define BOOT_MS 2500  /* how long the boot screen stays up once the board has started */
#define BATTERY_S 30  /* how often the battery is read */
#define HOLD_MS 1000  /* how long PRG is held to send a ping */

/* How long the clients must have been quiet before a setting that takes a restart is applied: one
 * that sends several at once, as setting a new node up does, has them all applied by one restart,
 * not one each. */
#define RESTART_QUIET_MS 2000
#define OFF_WARN_MS 2000   /* held this long, PRG warns that the board is turning off */
#define OFF_MS 5000        /* and this long, it turns off */
#define CONFIRM_S 10       /* held once on Phones or Reset, how long it asks to be sure */
#define EMPTY_CHECK_S 1800 /* turned off for an empty battery, how often it wakes to look again */
#define PROMPT_MS 2000     /* after something to see, how long a slow screen is prompted */
#define SCREEN_TRIES 5     /* writes failed in a row before the screen is given up */
/* For a person to read: the version and the board, which is all INFO's 31 has room for with a
 * release's version and the longer boards' names. A board with nowhere to put an update says its
 * name nowhere else (INFO's board is empty for it). */
#define FIRMWARE CONFIG_TERN_VERSION " " CONFIG_TERN_BOARD_NAME
#define FIRMWARE_BOARD_MAX 14   /* heltec-tracker, wio-tracker-l1 */
#define FIRMWARE_VERSION_MAX 16 /* what that leaves: 10.10.10-alpha.1 */
/* The name a client finds an image by: tern-<board>-<region>-... */
#define BOARD CONFIG_TERN_BOARD_NAME
/* An update with nothing new for this long is no longer shown on the screen. */
#define UPDATE_SHOWN_S 30
_Static_assert(FIRMWARE_VERSION_MAX + 1 + FIRMWARE_BOARD_MAX <= TERN_COMPANION_FIRMWARE_MAX,
               "the longest version and board fit in INFO");
/* Each apart, so that CI, which builds 0.0.0-dev, finds a board's name too long for a release. */
_Static_assert(sizeof CONFIG_TERN_BOARD_NAME - 1 <= FIRMWARE_BOARD_MAX, "the board fits in INFO");
_Static_assert(sizeof CONFIG_TERN_VERSION - 1 <= FIRMWARE_VERSION_MAX, "the version fits in INFO");
#define SETTINGS_MAGIC 0x54530001u
#define IDS_EARLIER 0x10000u /* past the message ids of a build that did not keep them */
#define PASSKEY_RANDOM TERN_C_PASSKEY_DEFAULT /* the default: random on a screen, or 123456 */

static struct tern_radio radio;
static struct tern_radio_config cfg;
static const struct tern_region *region;
static bool off_profile; /* the frequency, modulation or sync word is not the region's */
static struct tern_duty duty;
static struct tern_airtime budget; /* the airtime budget, beside the region's account */
static struct demo demo;
static struct demo_slots demo_slots; /* its sessions */
static bool transmitting;
static struct tern_route route;
static struct tern_route_neighbour neighbours[NEIGHBOURS];
#ifdef CONFIG_TERN_DESTINATIONS_HEAP
#define DESTINATIONS_LEAST 128  /* the static table, if the heap gives none */
#define HEAP_KEPT (64u * 1024u) /* what a table from the heap leaves of it */
static struct tern_route_dest destinations_kept[DESTINATIONS_LEAST];
#else
#define DESTINATIONS_LEAST DESTINATIONS
static struct tern_route_dest destinations_kept[DESTINATIONS];
#endif
static struct tern_route_dest *destinations = destinations_kept;
static size_t destinations_n = DESTINATIONS_LEAST;
static uint16_t route_seq_saved;
/* Announce numbers are stored this far ahead, so that none is sent twice across a restart: the
 * specification's NUMBER_SAVE. */
#define NUMBER_SAVE 256
/* Whether a routing frame has gone on the air since the board started: until one has, numbers are
 * stored ahead one at a time, so that a board that keeps restarting before anything goes uses up
 * one number a restart, not NUMBER_SAVE. */
static bool route_on_air;
static bool route_out;   /* the frame on the air is the router's */
static int8_t power_now; /* what the radio is set to send at, or POWER_UNSET */
static uint8_t route_frame[TERN_ROUTE_FRAME_MAX]; /* the router's, until it has gone */
static size_t route_len;
static int8_t route_dbm;
static tern_time route_retry; /* when to try it again, if the radio refused it */
static struct tern_forward forward;
static struct tern_forward_slot forward_slots[FORWARD_SLOTS];

/* Frames for every node: a group's (tern/flood.h). */
#define FLOOD_SLOTS 4 /* this board's and those it passes on, waiting their turn: 1.1 kB */
#define FLOODING 4    /* this board's own group messages not yet on the air */
static struct tern_flood flood;
static struct tern_flood_slot flood_slots[FLOOD_SLOTS];
static uint8_t flood_seen[TERN_FLOOD_SEEN][TERN_FLOOD_ID];
static bool flood_out; /* the frame on the air is the flooder's */
static uint8_t flood_handle;
static tern_time flood_retry;
/* A group message handed to the flooder, by the nonce its frame carries: sent once it has gone. */
static struct {
    uint32_t id;
    uint8_t nonce[TERN_GROUP_NONCE];
    uint8_t frame_id[TERN_FLOOD_ID]; /* the flooder's name for its frame */
} flooding[FLOODING];
/* A position handed to the flooder for a group, by the group's place and id: let go of if the
 * group is left, or no longer shared with, before it goes (link_group_position_wanted()). */
static struct {
    bool on;
    bool stopped; /* the stopped position, which goes though sharing is off */
    size_t place;
    uint8_t group[TERN_COMPANION_GROUP];
    uint8_t frame_id[TERN_FLOOD_ID];
} positioning[FLOODING];
static int flood_own = -1; /* which of them the frame on the air is, or -1 */
/* How long this board's own frames waiting will wait for its airtime budget, as a client is told
 * (draft/airtime.md, "What a client is told"): the forwarder's, which the loop offers first, then
 * the flooder's, each in its order. Worked out afresh each turn of the loop; the region's wait,
 * which takes longer to work out, at most once a second. */
#define OWN_WAITING (FORWARD_SLOTS + FLOOD_SLOTS)
static struct {
    size_t forward_n, n;
    uint8_t handle[OWN_WAITING];
    uint16_t wait_s[OWN_WAITING];
    uint32_t region_s;
    tern_time region_at; /* when region_s was worked out, or -1 for not yet */
} own_waits = {.region_at = -1};
static bool forward_out;       /* the frame on the air is the forwarder's */
static uint8_t forward_handle; /* and this is the forwarder's name for it */
static tern_time forward_retry;
static tern_time forward_quiet; /* how long to listen once the frame on the air has gone */
/* This board's messages that the forwarder has and that are not yet acknowledged or given up. */
/* A position's place among the pending: it has no message id, and what becomes of it is the
 * link's to know (link_position_done()), not news. */
#define PENDING_POSITION UINT32_MAX
/* And a sleep notice's (draft/sleeping.md, "Telling the source"): the wake it told, in `wake`. */
#define PENDING_SLEEP (UINT32_MAX - 1)

static struct pending {
    uint32_t id; /* the link's, PENDING_POSITION, PENDING_SLEEP, or 0 for a free place */
    uint32_t counter;
    int slot; /* the session it was sealed in (demo.s) */
    uint8_t tag[TERN_FORWARD_TAG];
    uint8_t goes;                 /* times it has gone on the air */
    tern_time at;                 /* when it was handed over */
    uint32_t via;                 /* the neighbour it last went to (ROUTE) */
    uint32_t air_ms;              /* when it first went on the air, in ms, or 0 for not yet */
    uint8_t to[TERN_ADDRESS_LEN]; /* a position's: whose it is, though its session be replaced */
    uint16_t wake;                /* a sleep notice's: the wake it told */
} pending[PENDING];

/* Leaves that sleep (draft/sleeping.md, doze.h). The radio asleep between polls, and how long it
 * has been; for each session, the wake its peer said it sleeps for (0 for not) and the wake this
 * board last had acknowledged as its own (0 for not sleeping, which a peer takes until told). Both
 * kept across a restart (wake_save()): a peer tells a wake once, and does not know this board
 * restarted. And what a relay holds for the sleeping leaves that keep it, from the heap or static,
 * or none. */
static struct doze doze;
static uint16_t peer_wake[DEMO_PEERS];
static uint16_t wake_told[DEMO_PEERS];
static tern_time sleep_tell_retry;
static tern_time sleep_sessions_at;
#define KEEPER_FRAMES                                                                              \
    (2 * TERN_SLEEP_HOLD_LEAF) /* two sleeping leaves, as the specification asks */
#if defined(__ZEPHYR__)
static struct tern_forward_kept keeper_store[KEEPER_FRAMES];
#endif
/* The handshake frame of this board's that the forwarder keeps, and sends again until its answer
 * comes: message_1 or message_3 of a handshake this board began. */
static struct {
    bool kept;
    uint8_t hdr;
    uint8_t tag[TERN_FORWARD_TAG];
} contact_kept;
static uint32_t held_back; /* times a frame waited for one being received to end */
static bool holding;
static tern_time tx_deadline; /* when a frame on the air should certainly have finished */
static tern_time led_until;
/* What the bench screen shows that nothing else keeps. */
static uint32_t frames_out, frames_in;
static tern_time air_total;
static tern_time heard_total; /* the airtime of every frame received whole */
static char last_text[STATUS_TEXT];
static tern_time last_at; /* when last_text was heard, or 0 for nothing yet */
static struct display screen;
static bool have_screen;
/* What the screen shows is a scene (scene.h), made by poll_screen() every SCREEN_MS or by a screen
 * drawn outside the loop, and drawn by present(). A colour panel is sent it a band a turn, so it is
 * kept here meanwhile. A monochrome screen draws it at once, so it is made on the stack: a classic
 * ESP32 has room on its stack and none to spare in its static RAM. */
#if TERN_COLOUR
static struct scene on_screen;
#define SCENE(name) struct scene *name = &on_screen
#else
#define SCENE(name)                                                                                \
    struct scene name##_made;                                                                      \
    struct scene *name = &name##_made
#endif
#if TERN_COLOUR
/* A colour panel the board has (board_screen_colour()), drawn a band of rows at a time: each band
 * is drawn into band_px, and sent only if it is not the picture the panel already shows, as far
 * as a hash of it can tell. */
#define BAND_ROWS 15
#define PANEL_W_MAX 320 /* the T-Deck's, the largest; the T114's is 240x135 */
#define PANEL_H_MAX 240
static bool colour;
static int colour_w, colour_h;
static uint16_t band_px[PANEL_W_MAX * BAND_ROWS];
static uint32_t band_hash[PANEL_H_MAX / BAND_ROWS];
static int band_next; /* the next band of the scene to draw, or past the last once all are */
#else
#define colour false
#endif
/* The page shown: one of the user's (enum ui_page), or past them, the bench screen's. */
static int screen_page;
static int8_t menu_choice = -1; /* More's menu: the choice shown as chosen, or -1 while closed */
static uint8_t message_shown;   /* which message the Messages page shows, counted from the newest */
static uint16_t nearby_first; /* the first node the Nearby page shows, most recently heard first */
static uint8_t group_shown;   /* which group the Groups page shows, counted from the first held */
/* The user held PRG on the Groups page to see the join code of the group it shows. Only while that
 * page is shown and the screen is lit: the code is the group's secret (draft/groups.md). */
static bool group_code;
static uint8_t group_code_id[TERN_COMPANION_GROUP]; /* the group it was asked for, and no other */
static int confirm_page = -1; /* the page asking to be sure of what a second hold does, or -1 */
static tern_time confirm_until;
/* The page shown was reached by a press, so its reader has seen it: a message shown because it
 * has just arrived is not read until a press says someone is looking. */
static bool screen_looked;
static tern_time screen_due;
static tern_time screen_retry; /* after a failed write, when to try again */
static unsigned screen_failures;
static bool screen_asleep;
static struct ui_start start_info; /* what the boot screen says, filled in as the board starts */
static tern_time boot_until;       /* until when the boot screen stays up, unless PRG is pressed */
static tern_time screen_woken;     /* the last reason to be on: a press, a message, a pairing */
static void screen_wake(void);

#if TERN_KEYBOARD
/* A message being written on the board's keyboard, in reply to the conversation the Messages page
 * showed as the first key was typed: to an address, or to a group. */
static struct {
    bool on, group;
    uint8_t to[TERN_ADDRESS_LEN]; /* the address, or the group's id and zeros */
    char who[UI_NAME + 1];
    uint8_t len;
    char text[TERN_COMPANION_TEXT_MAX];
    const char *error; /* why Enter did not send it, or NULL */
} draft;
/* Choosing whom a new message goes to, before it is written: the chosen one of the contacts and
 * then the groups. */
static struct {
    bool on;
    uint8_t chosen;
} picking;
#endif

/* A message is being written, or whom it goes to chosen: the button then puts it away. */
static bool writing(void) {
#if TERN_KEYBOARD
    return draft.on || picking.on;
#else
    return false;
#endif
}

/* The companion link: the client's half of the conversation is link.c's; this is the port. */
static struct link companion;
static struct tern_companion_parser parser;
static uint32_t clock_base; /* seconds since 1970 as a client last set them, or 0 */
static tern_time clock_at;
/* A restart is due: once the clients have been quiet for RESTART_QUIET_MS, for a setting saved
 * that takes one, or at once, for an update. One byte, as a bool was: the classic ESP32's static
 * RAM has none to spare. */
#define RESTART_NONE 0
#define RESTART_QUIET 1
#define RESTART_NOW 2
static uint8_t restart_due;
/* A restart an owner asked for over the mesh, or a setting it changed needs: once the answer has
 * been delivered, or given up, or MANAGE_RESTART_WAIT has passed (answers_out()). */
#define MANAGE_RESTART_WAIT TERN_S(120)
static tern_time restart_asked_at;

static bool off_due; /* a client sent OFF: the board turns off once its answer has gone */
/* A client sent UPDATE_BOOTLOADER: the board restarts into its bootloader once its answer has
 * gone. */
static bool bootloader_due;
static bool wipe_due; /* a client sent WIPE: the board erases itself once its answer has gone */
/* The pairing window (draft/companion.md, "Bluetooth LE"): until when a passkey that is not shown
 * on the screen is taken, PAIR_WINDOW_S after a start by hand or a press of the button. 0 for
 * closed. And how many clients are bonded, as last counted. */
#define PAIR_WINDOW_S 180
static tern_time pair_until;
static unsigned bonds;
static bool have_ble;
static uint16_t battery_mv;      /* 0 for none, or not read */
static struct power_watch watch; /* whether the battery charges, or is empty (power.h) */
static unsigned off_shown;       /* while PRG is held to turn off, the seconds left shown, or 0 */
static bool phone;               /* a client is connected over Bluetooth, for Home to say */
static uint32_t pairing_passkey; /* shown on the screen while pairing, or PAIRING_NONE */

/* An update over the companion link: whether one is being written, and when its last bytes came. */
static bool update_open;
static tern_time update_at;
#define PAIRING_NONE 0xFFFFFFFFu
/* A message sealed and not yet with the forwarder: sealing takes a counter and saves the session,
 * so a frame the forwarder had no room for, or the flash refused, is kept and tried again, a
 * second apart, not sealed again on every turn of the loop. Of no use once its session is
 * replaced or dropped. */
static uint32_t sealed_id;
static int sealed_slot;
static uint8_t sealed[TERN_UNICAST_MAX_FRAME];
static size_t sealed_len;
static uint32_t sealed_counter;
static tern_time outgoing_retry;
/* The handshake begun for a message, and with whom. */
static bool contacting;
static uint8_t contacting_peer[TERN_ADDRESS_LEN];
/* The SNR each neighbour's last announce was heard at, which the router does not keep. */
static struct {
    uint32_t id;
    int8_t snr; /* quarter-dB */
} heard_snr[NEIGHBOURS];
static size_t heard_snr_next;

/* What a client changed that outlives a restart, over what the build chose. */
struct settings {
    uint32_t magic;
    uint8_t region; /* enum tern_region_id, or 0 for the build's */
    uint8_t role;   /* 0 leaf, 1 relay, or 0xFF for the build's */
    int8_t power;   /* dBm, or POWER_UNSET for the build's */
    uint32_t passkey;
    /* Added later: a board that saved its settings before has none, and takes the build's. */
    uint16_t screen_sleep; /* seconds, or 0 for never */
    /* Later still. Four bytes, so that the struct grows: one would sit in what was padding, and
     * read whatever an earlier build left there. */
    uint32_t screen_flags;
    /* Later again: presence cards (draft/cards.md), off on a board that saved none. */
    uint8_t cards; /* 1 to send them */
    uint8_t card_name_len;
    uint8_t card_name[TERN_CARD_NAME_MAX];
    /* And the satellite receiver (draft/companion.md, SET 7), on on a board that saved none. Four
     * bytes, for the reason screen_flags is. */
    uint32_t receiver_off; /* 1 if a client turned it off */
    /* And sleeping, as a leaf (doze.h's doze_setting()): off on a board that saved none. */
    uint32_t sleep;
    /* And the lock on Bluetooth (draft/managing.md, SET 10): unlocked on a board that saved none.
     */
    uint32_t locked;
};
#define SCREEN_BENCH 0x01u /* screen_flags: the bench screen's pages follow the user's */
#if CONFIG_TERN_SCREEN_BENCH
#define SCREEN_FLAGS SCREEN_BENCH
#else
#define SCREEN_FLAGS 0u
#endif
static struct settings settings = {SETTINGS_MAGIC,
                                   0,
                                   0xFF,
                                   POWER_UNSET,
                                   PASSKEY_RANDOM,
                                   CONFIG_TERN_SCREEN_SLEEP_S,
                                   SCREEN_FLAGS,
                                   0,
                                   0,
                                   {0},
                                   0,
                                   0,
                                   0};

/* Managing over the mesh (draft/managing.md): whether an owner's request is being answered, and a
 * SET of one on trial, with the settings it replaced. A trial is kept in flash, so that it goes on
 * across the restart that applies its setting, for a whole TERN_MANAGE_TRIAL from the start. */
static bool managing;
struct trial_saved {
    uint32_t on;
    struct settings old;
};
static struct trial_saved trial;
static tern_time trial_end;

/* The bench: test frames sent on a timer, and counts of what was received. */
#define BEACON_LEN 24
static const char beacon_text[BEACON_LEN - 4] = "tern sync word test ";
static bool bench;
static uint32_t beacon_left, beacon_sent, beacon_number;
static tern_time beacon_gap, beacon_next;
static bool beacon_running;
static uint32_t bench_ours, bench_others; /* frames received: test frames, and anything else */
static int32_t bench_rssi, bench_snr_cdb; /* summed over the test frames */

/* --- Storage (platform.h) --------------------------------------------------------------------- */

static bool store_load(void *ctx, const char *key, void *buf, size_t len) {
    (void)ctx;
    return plat_store_load(key, buf, len);
}

static bool store_save(void *ctx, const char *key, const void *buf, size_t len) {
    (void)ctx;
    return plat_store_save(key, buf, len);
}

/* Whether the board had an identity when it started, or made one (link_load_ids()). */
static bool had_identity;

/* The platform's generator, a true one (platform.h). */
static bool board_random(void *ctx, uint8_t *buf, size_t len) {
    (void)ctx;
    return plat_random(buf, len);
}

/* --- Updates (platform.h) --------------------------------------------------------------------- */

static void update_abandon(void) {
    if (update_open) {
        plat_update_abandon();
        update_open = false;
    }
}

static bool link_update_begin(void *ctx, uint32_t size) {
    (void)ctx;
    update_abandon();
    if (!plat_update_begin(size)) {
        return false;
    }
    update_open = true;
    update_at = board_now();
    /* The region is the build's until a client sets one, and an image of another region's build
     * would start on that region's frequency: the one this board is on is kept, whatever the
     * image. */
    if (settings.region == 0) {
        struct settings next = settings;
        for (int id = TERN_REGION_US915; id < TERN_REGION_END; id++) {
            next.region =
                tern_region((enum tern_region_id)id) == region ? (uint8_t)id : next.region;
        }
        if (!store_save(NULL, "settings", &next, sizeof next)) {
            update_abandon(); /* the region could not be kept: not now */
            return false;
        }
        settings = next;
    }
    printf("an update of %lu bytes begins\n", (unsigned long)size);
    return true;
}

static bool link_update_write(void *ctx, uint32_t offset, const uint8_t *data, size_t len) {
    (void)ctx;
    (void)offset; /* the link gives the bytes in order */
    if (!update_open || !plat_update_write(data, len)) {
        printf("the update could not be written to flash; it starts again\n");
        update_open = false;
        return false;
    }
    update_at = board_now();
    screen_wake();
    return true;
}

/* The image is whole and its digest right: it runs if the platform finds it firmware for this
 * board (plat_update_finish()). */
static uint8_t link_update_run(void *ctx) {
    (void)ctx;
    if (!update_open) {
        return TERN_C_ERR_NOT_THERE;
    }
    update_open = false;
    char version[32];
    uint8_t err = plat_update_finish(version, sizeof version);
    if (err == TERN_C_ERR_NOT_AN_IMAGE) {
        printf("the update is not an image this board runs\n");
    }
    if (err != 0) {
        return err;
    }
    printf("the update is whole: restarting into %s\n", version);
    restart_due = RESTART_NOW;
    return 0;
}

/* WIPE: the board erases everything and restarts as new once the answer has gone. */
static uint8_t link_wipe(void *ctx) {
    (void)ctx;
    wipe_due = true;
    return 0;
}

/* UPDATE_BOOTLOADER: the link has checked that the board updates this way. */
static uint8_t link_bootloader(void *ctx) {
    (void)ctx;
    bootloader_due = true;
    return 0;
}

/* RESTART: once the answer is out, and over the mesh once it has been delivered (answers_out()). */
static uint8_t link_restart(void *ctx) {
    (void)ctx;
    restart_due = RESTART_NOW;
    restart_asked_at = board_now();
    return 0;
}

/* A signal-to-noise ratio in centibels, as the radio gives it, written as dB: -725 is "-7.25". */
static const char *db_text(int cb, char out[12]) {
    snprintf(out, 12, "%s%d.%02d", cb < 0 ? "-" : "", (cb < 0 ? -cb : cb) / 100,
             (cb < 0 ? -cb : cb) % 100);
    return out;
}

/* Traces this board began (TRACE, draft/forwarding.md "Traces"), by the link's id for each. */
static struct {
    uint32_t id; /* 0 for a free place */
    uint32_t to;
    uint8_t tag[TERN_FORWARD_TAG];
    uint32_t air_ms; /* when it first went on the air, or 0 for not yet */
    bool told;       /* its first STATE has been told */
} traces[LINK_TRACES];

/* Milliseconds by the board's clock, never 0: a time to take another from, kept to 32 bits. */
static uint32_t now_ms(void) {
    uint32_t ms = (uint32_t)(board_now() / 1000000);
    return ms ? ms : 1;
}

static uint8_t link_trace(void *ctx, uint32_t id, uint32_t to) {
    (void)ctx;
    int free_at = -1;
    if (to == route.id) {
        return TERN_C_ERR_REFUSED;
    }
    for (int i = 0; i < LINK_TRACES; i++) {
        if (traces[i].id != 0 && traces[i].to == to) {
            return TERN_C_ERR_NOT_NOW;
        }
        free_at = traces[i].id == 0 && free_at < 0 ? i : free_at;
    }
    if (free_at < 0 || tern_forward_tracing(&forward, to)) {
        return free_at < 0 ? TERN_C_ERR_FULL : TERN_C_ERR_NOT_NOW;
    }
    uint8_t tag[TERN_FORWARD_TAG];
    if (!board_random(NULL, tag, sizeof tag) ||
        !tern_forward_trace(&forward, board_now(), to, tag)) {
        return TERN_C_ERR_FULL;
    }
    traces[free_at].id = id;
    traces[free_at].to = to;
    memcpy(traces[free_at].tag, tag, sizeof tag);
    traces[free_at].air_ms = 0;
    traces[free_at].told = false;
    return 0;
}

static int trace_tagged(const uint8_t *tag) {
    for (int i = 0; i < LINK_TRACES; i++) {
        if (traces[i].id != 0 && memcmp(traces[i].tag, tag, TERN_FORWARD_TAG) == 0) {
            return i;
        }
    }
    return -1;
}

/* For testing only: routing ids whose routing frames this board does not hear, so that boards on
 * one desk make a line of hops ('ignore'). Not saved: a restart hears everyone again. */
#define IGNORED 4
static uint32_t ignored[IGNORED];

static bool ignoring(const uint8_t *frame, size_t len) {
    /* Every routing frame but a request names its sender at offset 1 (draft/routing.md). */
    if (len < 5 || frame[0] == TERN_HDR_REQUEST) {
        return false;
    }
    uint32_t id =
        (uint32_t)frame[1] << 24 | (uint32_t)frame[2] << 16 | (uint32_t)frame[3] << 8 | frame[4];
    for (int i = 0; i < IGNORED; i++) {
        if (ignored[i] != 0 && ignored[i] == id) {
            return true;
        }
    }
    return false;
}

/* The owners, after a count of them: a record is never empty. */
static size_t link_load_owners(void *ctx, uint8_t *buf, size_t cap) {
    uint8_t b[1 + LINK_OWNERS * TERN_ADDRESS_LEN];
    (void)ctx;
    size_t n = plat_store_read("owners", b, sizeof b);
    if (n < 1 || n != 1 + (size_t)b[0] * TERN_ADDRESS_LEN || n - 1 > cap) {
        return 0;
    }
    memcpy(buf, b + 1, n - 1);
    return n - 1;
}

static bool link_save_owners(void *ctx, const uint8_t *buf, size_t len) {
    uint8_t b[1 + LINK_OWNERS * TERN_ADDRESS_LEN];
    if (len > LINK_OWNERS * TERN_ADDRESS_LEN) {
        return false;
    }
    b[0] = (uint8_t)(len / TERN_ADDRESS_LEN);
    memcpy(b + 1, buf, len);
    return store_save(ctx, "owners", b, 1 + len);
}

/* OFF: every board can be turned on again, by PRG or by RESET, so none refuses it. */
static uint8_t link_off(void *ctx) {
    (void)ctx;
    off_due = true;
    return 0;
}

/* --- Sending and receiving -------------------------------------------------------------------- */

static void flash_led(void) {
    board_led(true);
    led_until = board_now() + (tern_time)LED_MS * 1000000;
}

static const char *result_text(enum demo_result r) {
    switch (r) {
    case DEMO_OK:
        return "ok";
    case DEMO_UNPAIRED:
        return "no session yet: type 'contact <the other board's address>' here, or 'contact "
               "<this board's address>' on the other board";
    case DEMO_OWN_ADDRESS:
        return "that is this board's own address; give the other board's";
    case DEMO_BAD_ADDRESS:
        return "that is not a valid address";
    case DEMO_NO_RANDOM:
        return "the board has no random numbers to make a key from";
    case DEMO_STORE_FAILED:
        return "could not save the session to flash, so nothing was sent";
    case DEMO_FULL:
        return "this board holds as many sessions as it can; 'peers' lists them, and 'drop "
               "<number>' ends one";
    case DEMO_SPENT:
        return "this session has used every counter; make contact again";
    case DEMO_TOO_LONG:
        return "too long: at most 232 bytes";
    }
    return "?";
}

/* Whether a frame must wait: the radio is receiving one, and a node does not start to send over
 * it (draft/forwarding.md, "Listening first"). Asked of the chip just before each frame, since a
 * frame can begin at any moment; the bench's frames are not held, which measures the radio and
 * not the protocol. A radio with no way to tell holds nothing; one that fails to answer holds the
 * frame, since it may be receiving. */
static bool held(void) {
    bool is = tern_radio_receiving(&radio) != 0;
    held_back += is && !holding;
    holding = is;
    return is;
}

/* Puts a frame on the air at so many dBm. Returns its time on air, or 0 if the radio refused it. */
static tern_time transmit_at(const uint8_t *frame, size_t len, int8_t dbm) {
    tern_time air = tern_lora_airtime(&cfg.mod, (uint32_t)len);
    if (!tern_duty_allows(&duty, board_now(), air)) {
        printf("not sent: this board has transmitted as much as %s allows in %lu s. Wait, and "
               "try again.\n",
               region->name, (unsigned long)region->duty_window_s);
        return 0;
    }
    /* Counted, and the count saved, before the frame goes: a restart must not forget it. */
    tern_duty_charge(&duty, board_now(), air);
    if (region->duty_ppm < TERN_DUTY_UNLIMITED) {
        tern_time used = tern_duty_used(&duty, board_now());
        if (!store_save(NULL, "airtime", &used, sizeof used)) {
            printf("not sent: could not save the count of time on air to flash\n");
            return 0;
        }
    }
    int err = TERN_OK;
    if (dbm != power_now) {
        /* The radio interface sets power with everything else. */
        struct tern_radio_config at = cfg;
        at.tx_power_dbm = dbm;
        err = tern_radio_configure(&radio, &at);
        /* A configuration that fails leaves the radio set to nothing: whatever is asked for
         * next, it is configured again. */
        power_now = err == TERN_OK ? dbm : POWER_UNSET;
    }
    if (err == TERN_OK) {
        err = tern_radio_transmit(&radio, frame, (uint32_t)len);
    }
    if (err != TERN_OK) {
        printf("radio error %d: not sent\n", err);
        if (power_now == POWER_UNSET && tern_radio_configure(&radio, &cfg) == TERN_OK) {
            power_now = cfg.tx_power_dbm;
            tern_radio_receive(&radio);
        }
        return 0;
    }
    transmitting = true;
    frames_out++;
    air_total += air;
    tx_deadline = board_now() + air + 2000000000LL;
    flash_led();
    return air;
}

static tern_time transmit(const uint8_t *frame, size_t len) {
    return transmit_at(frame, len, cfg.tx_power_dbm);
}

static uint32_t clock_now(void) {
    if (clock_base == 0) {
        return 0;
    }
    return clock_base + (uint32_t)((board_now() - clock_at) / 1000000000LL);
}

/* Queues a message to the peer last used or chosen, as a client's would be: poll_outgoing()
 * sends it. */
static void send(const char *text) {
    if (demo.last < 0) {
        printf("not sent: %s\n", result_text(DEMO_UNPAIRED));
        return;
    }
    if (strlen(text) > TERN_COMPANION_TEXT_MAX) {
        printf("not sent: too long: at most %d bytes\n", TERN_COMPANION_TEXT_MAX);
        return;
    }
    if (link_add(&companion, demo.s[demo.last].peer, clock_now(), TERN_C_WAITING,
                 TERN_C_WAIT_UNNAMED, (const uint8_t *)text, strlen(text)) == 0) {
        printf("not sent: no room for another message, or nothing to send\n");
    }
}

static struct pending *pending_free(void) {
    for (int i = 0; i < PENDING; i++) {
        if (pending[i].id == 0) {
            return &pending[i];
        }
    }
    return NULL;
}

static struct pending *pending_tagged(const uint8_t *tag) {
    for (int i = 0; i < PENDING; i++) {
        if (pending[i].id != 0 && memcmp(pending[i].tag, tag, TERN_FORWARD_TAG) == 0) {
            return &pending[i];
        }
    }
    return NULL;
}

/* Seals a message, once, and hands it to the forwarder, which sends it, and sends it again, until
 * the peer acknowledges it or it is given up. False if it could not be handed over now, with
 * *gone set if it never will be. */
static bool hand_over(const struct link_message *x, struct pending *p, bool *gone) {
    *gone = false;
    int slot = demo_peer(&demo, x->address);
    if (slot < 0) {
        return false; /* dropped since it was asked for: poll_outgoing() makes contact again */
    }
    if (sealed_id != x->id) {
        /* An invite is a message for the peer's node: its group's secret and name, sealed as a
         * message is, with the header that says whom it is for. */
        uint8_t invite[TERN_GROUP_INVITE_MAX > 1 + LINK_TEXT_ROOM ? TERN_GROUP_INVITE_MAX
                                                                  : 1 + LINK_TEXT_ROOM];
        const uint8_t *plain = x->text;
        size_t len = x->text_len;
        if (x->kind == LINK_KIND_INVITE) {
            len = link_invite_write(&companion, x, invite);
            plain = invite;
            if (len == 0) {
                *gone = true; /* its group was left since */
                return false;
            }
        } else if (x->kind == LINK_KIND_MANAGE || x->kind == LINK_KIND_ANSWER ||
                   x->kind == LINK_KIND_NOTICE) {
            /* A request to manage, an answer or a notice, after its kind (draft/managing.md). */
            invite[0] = x->kind == LINK_KIND_MANAGE   ? TERN_MANAGE_REQUEST
                        : x->kind == LINK_KIND_ANSWER ? TERN_MANAGE_ANSWER
                                                      : TERN_MANAGE_OWNERS;
            memcpy(invite + 1, x->text, x->text_len);
            len = 1 + (size_t)x->text_len;
            plain = invite;
        }
        sealed_counter = demo.s[slot].session.tx.next;
        enum demo_result r = x->kind != LINK_KIND_MESSAGE && x->kind != LINK_KIND_GROUP
                                 ? demo_seal_node(&demo, slot, plain, len, sealed)
                                 : demo_seal(&demo, slot, plain, len, sealed);
        tern_wipe(invite, sizeof invite);
        if (r != DEMO_OK) {
            printf("not sent: %s\n", result_text(r));
            *gone = r == DEMO_SPENT;
            return false;
        }
        sealed_id = x->id;
        sealed_slot = slot;
        sealed_len = len + TERN_UNICAST_OVERHEAD;
    }
    /* An acknowledgement names its message by its tag alone, and so does the forwarder. Four
     * bytes can be the tag of two messages, so one that shares a tag with a message still on its
     * way waits for that one to end: the tags of those on their way are then all different. */
    if (pending_tagged(&sealed[TERN_FORWARD_HEAD]) != NULL) {
        return false;
    }
    if (!tern_forward_send(&forward, board_now(), demo_peer_id(&demo, slot), sealed, sealed_len,
                           true, INT8_MIN)) {
        return false; /* no room: every slot holds a frame */
    }
    *p = (struct pending){.id = x->id, .counter = sealed_counter, .slot = slot, .at = board_now()};
    memcpy(p->tag, &sealed[TERN_FORWARD_HEAD], TERN_FORWARD_TAG);
    sealed_id = 0;
    return true;
}

/* The sleeping leaves a relay keeps, kept across a restart (tern_route_kept_list()): without them,
 * a keeper that restarts answers none of a leaf's polls, and sends what it has for the leaf into
 * the air while it sleeps, until the leaf next announces. Saved when which leaves it keeps, or how
 * they sleep, changes, which is looked at every KEEPS_CHECK_S: not with each poll. */
#define KEEPS_KEY "keeps"
#define KEEPS_CHECK_S 10
struct keeps_saved {
    uint8_t count;
    struct tern_route_kept_saved k[TERN_ROUTE_KEPT_LEAVES];
};
static uint32_t keeps_sum;
static tern_time keeps_check_at;

static void keeps_load(void) {
    struct keeps_saved s;
    if (forward.kept_cap == 0) {
        return;
    }
    if (store_load(NULL, KEEPS_KEY, &s, sizeof s) && s.count <= TERN_ROUTE_KEPT_LEAVES) {
        tern_route_kept_restore(&route, board_now(), s.k, s.count);
        if (s.count != 0) {
            printf("sleeping leaves: keeping %u again, as before the restart\n", (unsigned)s.count);
        }
    }
    (void)tern_route_kept_list(&route, s.k, TERN_ROUTE_KEPT_LEAVES, &keeps_sum);
}

static void poll_keeps(void) {
    struct keeps_saved s;
    uint32_t sum;
    if (forward.kept_cap == 0 || board_now() < keeps_check_at) {
        return;
    }
    keeps_check_at = board_now() + TERN_S(KEEPS_CHECK_S);
    memset(&s, 0, sizeof s);
    s.count = (uint8_t)tern_route_kept_list(&route, s.k, TERN_ROUTE_KEPT_LEAVES, &sum);
    if (sum != keeps_sum && store_save(NULL, KEEPS_KEY, &s, sizeof s)) {
        keeps_sum = sum;
    }
}

/* What a session's two ends said of sleeping, kept under the session's place with its peer's
 * address, which a restart checks: the place may hold another session by then. */
struct wake_saved {
    uint8_t peer[TERN_ADDRESS_LEN];
    uint16_t peer_wake, told;
};

static void wake_key(char out[8], int slot) { snprintf(out, 8, "wake%02d", slot); }

static void wake_save(int slot) {
    struct wake_saved w = {.peer_wake = peer_wake[slot], .told = wake_told[slot]};
    char key[8];
    memcpy(w.peer, demo.s[slot].peer, TERN_ADDRESS_LEN);
    wake_key(key, slot);
    if (!store_save(NULL, key, &w, sizeof w)) {
        printf("(could not save what peer %d said of sleeping: told again after a restart)\n",
               slot + 1);
    }
}

/* At start, once the forwarder runs: what each session's ends said of sleeping, as kept. */
static void wakes_load(void) {
    for (int i = 0; i < DEMO_PEERS; i++) {
        struct wake_saved w;
        char key[8];
        wake_key(key, i);
        if (demo.s[i].role == 0 || !store_load(NULL, key, &w, sizeof w) ||
            memcmp(w.peer, demo.s[i].peer, TERN_ADDRESS_LEN) != 0) {
            continue;
        }
        if (w.peer_wake != 0 && tern_sleep_wake_ok(w.peer_wake)) {
            peer_wake[i] = w.peer_wake;
            tern_forward_wake(&forward, demo_peer_id(&demo, i), w.peer_wake);
        }
        if (w.told == 0 || tern_sleep_wake_ok(w.told)) {
            wake_told[i] = w.told;
        }
    }
}

/* A session was replaced or dropped: what was sent in it can no longer be acknowledged, so the
 * forwarder lets go of it, and the client is told. Other sessions' messages go on. */
static void pending_drop(int slot, bool tell) {
    /* What either end said of sleeping was said in the old session. */
    if (peer_wake[slot] != 0 || wake_told[slot] != 0) {
        peer_wake[slot] = 0;
        wake_told[slot] = 0;
        wake_save(slot);
    }
    if (sealed_id != 0 && sealed_slot == slot) {
        sealed_id = 0; /* a frame sealed in the old session is no use in the new */
    }
    for (int i = 0; i < PENDING; i++) {
        if (pending[i].id != 0 && pending[i].slot == slot) {
            /* The forwarder's only way to let a message go: as if it had been acknowledged. */
            (void)tern_forward_acked(&forward, pending[i].tag);
            if (pending[i].id == PENDING_POSITION) {
                link_position_done(&companion, pending[i].to);
            } else if (pending[i].id == PENDING_SLEEP) {
                /* Told again in the new session, if there is one. */
            } else if (tell) {
                link_state(&companion, pending[i].id, TERN_C_NOT_DELIVERED, 0, 0);
            }
            pending[i].id = 0;
        }
    }
}

/* The handshake frame the forwarder keeps has been answered, or its handshake is over. */
static void contact_let_go(void) {
    if (contact_kept.kept) {
        (void)tern_forward_done(&forward, contact_kept.hdr, contact_kept.tag);
        contact_kept.kept = false;
    }
}

/* Hands a handshake frame to the forwarder, which sends it by a route as it does a message. The
 * two a board sends when it begins a handshake are kept there until answered; the two it sends
 * in answer go once, and again when the other board asks again. `back` is, for a frame that
 * answers one received, what the forwarder said the node it came from needs, and INT8_MIN for
 * message_1, which answers none. False if it could not be taken. */
static bool send_contact(const uint8_t *frame, size_t len, int8_t back) {
    bool keep = frame[0] == TERN_HDR_CONTACT_1 || frame[0] == TERN_HDR_CONTACT_1 + 2;
    if (keep) {
        contact_let_go();
    }
    if (!tern_forward_send(&forward, board_now(), tern_contact_destination(frame), frame, len, keep,
                           back)) {
        printf("first contact: message_%d not sent: %s\n", frame[0] - 0x50,
               keep ? "no room for it" : "no route back yet, or no room; it goes when asked again");
        return false;
    }
    if (keep) {
        contact_kept.kept = true;
        contact_kept.hdr = frame[0];
        memcpy(contact_kept.tag, frame + TERN_FORWARD_HEAD, TERN_FORWARD_TAG);
    }
    return true;
}

/* The handshake this board began is over, with no session made. */
static void contact_gave_up(void) {
    contact_let_go();
    (void)demo_abandon(&demo);
    if (contacting) {
        contacting = false;
        link_unreachable(&companion, contacting_peer);
    }
}

/* An address in its text form (draft/sharing.md): sixty-four upper-case hex digits. */
static void print_address(const uint8_t address[TERN_ADDRESS_LEN]) {
    char text[TERN_ADDRESS_TEXT_LEN + 1];
    tern_address_text(address, text);
    fputs(text, stdout);
}

/* An announce's sender, at offset 1 (draft/routing.md), and the SNR it was heard at. */
static void note_snr(const uint8_t *frame, int8_t snr) {
    uint32_t id =
        (uint32_t)frame[1] << 24 | (uint32_t)frame[2] << 16 | (uint32_t)frame[3] << 8 | frame[4];
    for (size_t i = 0; i < NEIGHBOURS; i++) {
        if (heard_snr[i].id == id) {
            heard_snr[i].snr = snr;
            return;
        }
    }
    heard_snr[heard_snr_next].id = id;
    heard_snr[heard_snr_next].snr = snr;
    heard_snr_next = (heard_snr_next + 1) % NEIGHBOURS;
}

/* An acknowledgement that came to this board: taken only if it is of a message this board is
 * still waiting on, by the peer that message went to. */
static void heard_ack(const struct tern_radio_event *ev) {
    struct pending *p =
        ev->len == TERN_ACK_LEN ? pending_tagged(&ev->data[TERN_FORWARD_HEAD]) : NULL;
    if (p == NULL || !demo_acked(&demo, p->slot, p->counter, ev->data, ev->len)) {
        printf("(an acknowledgement of nothing this board is waiting on, at %d dBm)\n",
               ev->rssi_dbm);
        return;
    }
    flash_led();
    (void)tern_forward_acked(&forward, p->tag);
    /* How the acknowledgement came back: its hops, counted as the message's are. */
    uint8_t hops = ev->data[1] <= forward.config.hop_max
                       ? (uint8_t)(forward.config.hop_max + 1 - ev->data[1])
                       : 0;
    uint32_t took = p->air_ms ? now_ms() - p->air_ms : 0;
    char snr_db[12];
    printf("delivered #%lu: acknowledged %lld ms after it was handed over, %lu ms after it first "
           "went, having gone %u time%s; the acknowledgement came %s%u hop%s, at %d dBm, SNR "
           "%s dB\n",
           (unsigned long)p->counter, (long long)((board_now() - p->at) / 1000000),
           (unsigned long)took, p->goes, p->goes == 1 ? "" : "s", hops == 1 ? "direct, " : "", hops,
           hops == 1 ? "" : "s", ev->rssi_dbm, db_text(ev->snr_cdb, snr_db));
    if (p->id != PENDING_POSITION && p->id != PENDING_SLEEP) {
        link_route(&companion, &(struct link_route){.id = p->id,
                                                    .via = p->via,
                                                    .took = took,
                                                    .rssi = ev->rssi_dbm,
                                                    .hops = hops,
                                                    .goes = p->goes,
                                                    .snr = (int8_t)(ev->snr_cdb / 25)});
    }
    if (p->id == PENDING_POSITION) {
        link_position_done(&companion, p->to);
    } else if (p->id == PENDING_SLEEP) {
        wake_told[p->slot] = p->wake;
        wake_save(p->slot);
    } else {
        link_state(&companion, p->id, TERN_C_DELIVERED, 0, 0);
    }
    p->id = 0;
}

static void heard_ask(const struct tern_radio_event *ev);

/* A flooded frame: taken once however many copies come, passed on by the flooder if this board is
 * a relay, and opened if it is for a group this board holds. */
static void heard_flood(const struct tern_radio_event *ev) {
    struct tern_group *groups[LINK_GROUPS];
    static uint8_t text[TERN_GROUP_MAX_CONTENT + 1];
    struct tern_group_received got;
    if (!tern_flood_heard(&flood, board_now(), ev->data, ev->len)) {
        return;
    }
    if (ev->data[0] == TERN_HDR_CARD) {
        /* Who is about. One the link did not accept, forged or no newer than the one held among
         * them, is not passed on either (draft/cards.md, "Receiving"). */
        if (link_card_received(&companion, board_now(), ev->data, ev->len) != TERN_CARD_ACCEPTED) {
            uint8_t id[TERN_FLOOD_ID];
            tern_flood_id(ev->data, ev->len, id);
            (void)tern_flood_refuse(&flood, id);
            return;
        }
        /* Its address, number and name, and the signature after them. */
        const uint8_t *a = &ev->data[TERN_FLOOD_HEAD];
        int name_len = (int)ev->len - TERN_CARD_MIN;
        printf("a card from %02x%02x%02x%02x..., \"%.*s\", at %d dBm\n", a[0], a[1], a[2], a[3],
               name_len, (const char *)&ev->data[TERN_FLOOD_HEAD + TERN_ADDRESS_LEN + 4],
               ev->rssi_dbm);
        return;
    }
    link_groups(&companion, groups);
    if (tern_group_open(groups, LINK_GROUPS, route.id, ev->data, ev->len, text,
                        TERN_GROUP_MAX_CONTENT, &got) != TERN_OK ||
        got.verdict != TERN_GROUP_ACCEPTED) {
        return; /* another group's, most often: nothing to say */
    }
    /* Its writer's count goes to flash before anything is done with it: unsaved, a restart would
     * forget the count, and the same frame, sent again, would be taken a second time. */
    if (!link_group_heard(&companion)) {
        printf("a group frame dropped: its count could not be saved (storage full?)\n");
        return;
    }
    flash_led();
    if (got.node) {
        /* For this board, not words: a position, or a kind it does not know and lets go of. */
        if (got.len > 0 && text[0] == TERN_POSITION_KIND) {
            link_group_position_received(&companion, board_now(), got.group, got.from, text,
                                         got.len);
        }
        return;
    }
    text[got.len] = '\0';
    const struct link_group *g = &companion.groups[got.group];
    /* Who wrote is what the frame says, which any member could have written. */
    /* Its writer draws its hops (draft/flooding.md): it came this far at most, or one less. */
    uint8_t hops =
        ev->data[1] <= flood.config.hops ? (uint8_t)(flood.config.hops + 1 - ev->data[1]) : 0;
    char snr_db[12];
    printf("heard in \"%.*s\", from %08lx: \"%s\" at %d dBm, SNR %s dB, %u hop%s at most\n",
           (int)g->name_len, (const char *)g->name, (unsigned long)got.from, (const char *)text,
           ev->rssi_dbm, db_text(ev->snr_cdb, snr_db), hops, hops == 1 ? "" : "s");
    uint32_t kept = link_add_group(&companion, got.group, got.from, clock_now(), text, got.len);
    if (kept != 0) {
        link_route(&companion, &(struct link_route){.id = kept,
                                                    .rssi = hops ? ev->rssi_dbm : 0,
                                                    .hops = hops,
                                                    .snr = hops ? (int8_t)(ev->snr_cdb / 25) : 0});
        screen_wake();
    }
}

/* Ends a setting's trial: an owner has reached the board since (draft/managing.md, "Trial"). */
static void trial_end_confirmed(void) {
    if (trial.on) {
        trial.on = 0;
        (void)store_save(NULL, "trial", &trial, sizeof trial);
        printf("an owner was heard from again: the setting on trial stays\n");
    }
}

/* A request to manage this board, from a peer. An owner's ends any trial, and is answered over the
 * mesh; anyone else's is refused, or let go if one was refused lately. */
static void manage_heard(const uint8_t *request, size_t len, const uint8_t peer[TERN_ADDRESS_LEN]) {
    if (!link_owner(&companion, peer)) {
        bool refused;
        (void)link_manage(&companion, board_now(), peer, request, len, &refused);
        printf("a request to manage this board from ");
        print_address(peer);
        printf(", which is not an owner: %s\n",
               refused ? "refused" : "let go, a refusal having gone in the last minute");
        return;
    }
    trial_end_confirmed();
    trial.old = settings; /* what a SET in this request replaces */
    managing = true;
    (void)link_manage(&companion, board_now(), peer, request, len, NULL);
    managing = false;
    printf("managed by ");
    print_address(peer);
    printf(": request 0x%02x answered\n", len > 0 ? request[0] : 0);
    if (route.sleeping) {
        /* Its owner's next request, and the answer's acknowledgement, come in seconds, not at
         * its next wake (draft/managing.md#a-node-that-sleeps). */
        tern_time until;
        bool was = tern_route_polling_fast(&route, board_now(), &until);
        tern_route_poll_fast(&route, board_now(), TERN_MANAGE_POLL_S, TERN_MANAGE_AWAKE_S);
        if (!was) {
            printf("managed: polling every %d s for %d s\n", TERN_MANAGE_POLL_S,
                   TERN_MANAGE_AWAKE_S);
        }
    }
}

/* A message for this board itself, from a peer it shares a session with. Its first byte says
 * what it is: a position, which the link keeps if the peer is a contact, or an invite to a group,
 * which is kept for the user to take or leave: the board holds no group it was not told to.
 * Anything else is acknowledged, as the specification has it, and let go. */
static void heard_for_node(const uint8_t *plain, size_t len, const uint8_t peer[TERN_ADDRESS_LEN],
                           uint32_t counter) {
    uint8_t secret[TERN_GROUP_SECRET], name[TERN_GROUP_NAME_MAX];
    size_t name_len;
    if (len > 0 && plain[0] == TERN_POSITION_KIND) {
        link_position_received(&companion, board_now(), peer, counter, plain, len);
        return;
    }
    if (len > 0 && plain[0] == TERN_MANAGE_REQUEST) {
        manage_heard(plain + 1, len - 1, peer);
        return;
    }
    if (len > 0 && plain[0] == TERN_MANAGE_ANSWER) {
        link_managed(&companion, peer, plain + 1, len - 1);
        return;
    }
    if (len > 0 && plain[0] == TERN_MANAGE_OWNERS) {
        uint8_t contact[TERN_ADDRESS_LEN], owner, by;
        if (tern_manage_notice_read(plain, len, contact, &owner, &by)) {
            print_address(peer);
            printf(" says ");
            print_address(contact);
            printf(" %s one of its owners, %s\n", owner ? "is now" : "is no longer",
                   by == TERN_MANAGE_BY_MESH ? "by an owner over the mesh"
                                             : "over USB or Bluetooth");
            link_owners_notice(&companion, peer, plain, len);
        }
        return;
    }
    if (len > 0 && plain[0] == TERN_SLEEP_KIND) {
        uint16_t wake;
        int slot = demo_peer(&demo, peer);
        if (slot < 0 || !tern_sleep_content_read(plain, len, &wake)) {
            return; /* ignored, as the specification says */
        }
        bool changed = peer_wake[slot] != wake;
        peer_wake[slot] = wake;
        tern_forward_wake(&forward, demo_peer_id(&demo, slot), wake);
        if (changed) {
            wake_save(slot);
            link_wake_changed(&companion, peer);
        }
        sleep_sessions_at = 0; /* its session's waits, at once */
        print_address(peer);
        if (wake != 0) {
            printf(" sleeps: up to %lu s between wakes. Messages to it wait for it.\n",
                   (unsigned long)tern_sleep_wake_s(wake));
        } else {
            printf(" no longer sleeps\n");
        }
        return;
    }
    if (!tern_group_invite_read(plain, len, secret, name, &name_len)) {
        printf("(a message for this board that it does not know what to do with)\n");
        return;
    }
    printf("invited to the group \"%.*s\" by ", (int)name_len, (const char *)name);
    print_address(peer);
    printf(". A client can join it.\n");
    if (link_add_invite(&companion, peer, clock_now(), secret, name, name_len) != 0) {
        screen_wake();
    }
    tern_wipe(secret, sizeof secret);
}

/* Stores the router's sequence number whenever it has changed, so that a board made again starts
 * from it: a request heard may raise it, and so may the router itself when a leaf re-attaches
 * (tern/route.h), which happens in tern_route_poll(). Called after either. Returns whether what is
 * stored is the router's: until it is, no routing frame goes, which might carry the new one. */
static bool keep_seq(void) {
    if (route.seq != route_seq_saved && store_save(NULL, "seq", &route.seq, sizeof route.seq)) {
        route_seq_saved = route.seq;
    }
    return route.seq == route_seq_saved;
}

static void node_named(uint32_t id, const char *bare, char out[UI_NAME + 1]);
static void name_of(const uint8_t address[TERN_ADDRESS_LEN], char out[UI_NAME + 1]);

/* A trace for this board: answered, but by a leaf only for a node it shares a session with
 * (draft/forwarding.md, "Answering"). */
static void heard_trace(const struct tern_radio_event *ev, int8_t back) {
    uint32_t from = (uint32_t)ev->data[TERN_TRACE_FROM] << 24 |
                    (uint32_t)ev->data[TERN_TRACE_FROM + 1] << 16 |
                    (uint32_t)ev->data[TERN_TRACE_FROM + 2] << 8 | ev->data[TERN_TRACE_FROM + 3];
    char who[UI_NAME + 1];
    bool known = route.config.relay;
    for (int i = 0; !known && i < DEMO_PEERS; i++) {
        known = demo.s[i].role != 0 && demo_peer_id(&demo, i) == from;
    }
    node_named(from, "", who);
    if (!known) {
        printf("(a trace from %s, with whom this leaf has no session: not answered)\n", who);
        return;
    }
    bool answered =
        tern_forward_trace_answer(&forward, board_now(), ev->data, ev->len,
                                  (int16_t)(ev->snr_cdb / 25), TERN_TRACE_BY_DESTINATION, back);
    printf("traced by %s, %u hop%s: %s\n", who,
           (unsigned)((ev->len - TERN_TRACE_MIN) / TERN_TRACE_ENTRY + 1),
           (ev->len - TERN_TRACE_MIN) / TERN_TRACE_ENTRY == 0 ? "" : "s",
           answered ? "answered" : "not answered (too many lately, or no route back)");
}

static void print_entries(const uint8_t *e, size_t n) {
    for (size_t k = 0; k < n; k++, e += TERN_TRACE_ENTRY) {
        char who[UI_NAME + 1];
        uint32_t id = (uint32_t)e[0] << 24 | (uint32_t)e[1] << 16 | (uint32_t)e[2] << 8 | e[3];
        node_named(id, "", who);
        int q = (int8_t)e[4];
        printf(" > %s (%s%d.%02d dB)", who, q < 0 ? "-" : "", (q < 0 ? -q : q) / 4,
               (q < 0 ? -q : q) % 4 * 25);
    }
}

/* The answer to a trace of this board's: the way out and back, told to every client. */
static void heard_traced(const struct tern_radio_event *ev) {
    int i = trace_tagged(&ev->data[TERN_FORWARD_HEAD]);
    if (i < 0) {
        return;
    }
    uint8_t flags = ev->data[TERN_FORWARD_MIN], out = ev->data[TERN_FORWARD_MIN + 1];
    size_t n = (ev->len - TERN_TRACE_ANSWER_MIN) / TERN_TRACE_ENTRY;
    const uint8_t *e = &ev->data[TERN_TRACE_ANSWER_MIN];
    uint32_t took = traces[i].air_ms ? now_ms() - traces[i].air_ms : 0;
    int snr = ev->snr_cdb / 25;
    snr = snr > INT8_MAX ? INT8_MAX : snr < INT8_MIN ? INT8_MIN : snr;
    printf("trace #%lu to %08lx %s in %lu ms. Out: you", (unsigned long)traces[i].id,
           (unsigned long)traces[i].to,
           flags == TERN_TRACE_BY_KEEPER  ? "answered by its keeper, as it sleeps,"
           : flags == TERN_TRACE_BY_RELAY ? "got as far as a relay with no route on,"
                                          : "answered",
           (unsigned long)took);
    print_entries(e, out);
    /* Back from the node that answered, the last of the way out. */
    char answerer[UI_NAME + 1] = "?";
    if (out > 0) {
        const uint8_t *a = e + (size_t)(out - 1) * TERN_TRACE_ENTRY;
        node_named((uint32_t)a[0] << 24 | (uint32_t)a[1] << 16 | (uint32_t)a[2] << 8 | a[3], "",
                   answerer);
    }
    printf(". Back: %s", answerer);
    print_entries(e + (size_t)out * TERN_TRACE_ENTRY, n - out);
    char snr_db[12];
    printf(" > you (%s dB)\n", db_text(ev->snr_cdb, snr_db));
    link_state(&companion, traces[i].id, TERN_C_SENT, 0, 0);
    link_traced(&companion, traces[i].id, traces[i].to, flags, out, took, (int8_t)snr, e, n);
    traces[i].id = 0;
}

/* A frame heard, its plaintext, if it has one, opened into msg (TERN_UNICAST_MAX_PLAINTEXT + 1
 * bytes): heard() erases it after. */
static void heard_into(const struct tern_radio_event *ev, uint8_t *msg) {
    struct demo_received got;
    struct tern_forward_heard routed = {TERN_FORWARD_NOTHING, INT8_MIN};
    /* SNR comes in centibels: -725 is -7.25 dB. */
    const char *snr_sign = ev->snr_cdb < 0 ? "-" : "";
    int snr_abs = ev->snr_cdb < 0 ? -ev->snr_cdb : ev->snr_cdb;
    int snr_whole = snr_abs / 100, snr_frac = snr_abs % 100;

    if (ev->len > 0 && ev->data[0] == TERN_CARD_ASK) {
        heard_ask(ev);
        return;
    }
    if (tern_route_frame(ev->data, ev->len)) {
        if (ignoring(ev->data, ev->len)) {
            return; /* 'ignore': not heard, for a test */
        }
        /* The router takes quarters of a decibel, as the radio measures. */
        tern_time now = board_now();
        tern_route_heard(&route, now, ev->data, ev->len, (int16_t)(ev->snr_cdb / 25));
        /* Shown for a neighbour only once the router has taken its announce: one it could not
         * check says nothing of who sent it. */
        if (ev->len >= 5 && ev->data[0] == TERN_HDR_ANNOUNCE) {
            uint32_t id = (uint32_t)ev->data[1] << 24 | (uint32_t)ev->data[2] << 16 |
                          (uint32_t)ev->data[3] << 8 | ev->data[4];
            for (size_t i = 0; i < NEIGHBOURS; i++) {
                if (neighbours[i].used && neighbours[i].id == id && neighbours[i].heard == now) {
                    note_snr(ev->data, (int8_t)(ev->snr_cdb / 25));
                    break;
                }
            }
        }
        keep_seq();
        return;
    }
    if (tern_flood_frame(ev->data, ev->len)) {
        heard_flood(ev);
        return;
    }
    if (tern_forward_frame(ev->data, ev->len)) {
        /* The forwarder says whose it is: one for another board is passed on, if this board is a
         * relay and on its way, and otherwise let go by. */
        tern_forward_heard(&forward, board_now(), ev->data, ev->len, (int16_t)(ev->snr_cdb / 25),
                           &routed);
        if (routed.got == TERN_FORWARD_ACK) {
            heard_ack(ev);
        }
        if (routed.got == TERN_FORWARD_TRACE) {
            heard_trace(ev, routed.back);
        }
        if (routed.got == TERN_FORWARD_TRACED) {
            heard_traced(ev);
        }
        if (routed.got != TERN_FORWARD_MESSAGE && routed.got != TERN_FORWARD_CONTACT) {
            return;
        }
    }
    enum demo_heard what = demo_receive(&demo, board_now(), ev->data, ev->len, msg, &got);
    if (demo.h.phase != DEMO_INITIATING) {
        contact_let_go(); /* the handshake this board began is made, or failed */
    }
    switch (what) {
    case DEMO_HEARD_MESSAGE:
        flash_led();
        if (got.node) {
            heard_for_node(msg, got.msg_len, got.peer, got.counter);
            break;
        }
        msg[got.msg_len] = '\0';
        uint8_t hops = ev->data[1] <= forward.config.hop_max
                           ? (uint8_t)(forward.config.hop_max + 1 - ev->data[1])
                           : 0;
        char from[UI_NAME + 1];
        name_of(got.peer, from);
        printf("heard #%lu from %s \"%s\" at %d dBm, SNR %s%d.%02d dB, %s%u hop%s\n",
               (unsigned long)got.counter, from, (const char *)msg, ev->rssi_dbm, snr_sign,
               snr_whole, snr_frac, hops == 1 ? "direct, " : "", hops, hops == 1 ? "" : "s");
        /* As much as the screen keeps of it. */
        size_t keep = got.msg_len < sizeof last_text - 1 ? got.msg_len : sizeof last_text - 1;
        memcpy(last_text, msg, keep);
        last_text[keep] = '\0';
        last_at = board_now();
        screen_wake();
        uint32_t kept =
            link_add(&companion, got.peer, clock_now(), TERN_C_RECEIVED, 0, msg, got.msg_len);
        if (kept != 0) {
            link_route(&companion,
                       &(struct link_route){.id = kept,
                                            .rssi = hops ? ev->rssi_dbm : 0,
                                            .hops = hops,
                                            .snr = hops ? (int8_t)(ev->snr_cdb / 25) : 0});
        }
        if (kept != 0 && have_screen) {
            /* Shown at once, and read once someone presses PRG to say they saw it. */
            screen_page = UI_MESSAGES;
            message_shown = 0;
            screen_looked = false;
            screen_due = 0;
        }
        if (strncmp((const char *)msg, "ping", 4) == 0) {
            char reply[64];
            snprintf(reply, sizeof reply, "pong to #%lu: %d dBm, SNR %s%d.%02d dB",
                     (unsigned long)got.counter, ev->rssi_dbm, snr_sign, snr_whole, snr_frac);
            send(reply);
        }
        break;
    case DEMO_HEARD_COPY:
        printf("heard #%lu again: its acknowledgement did not get back, and is sent again\n",
               (unsigned long)got.counter);
        break;
    case DEMO_HEARD_CONTACT:
        flash_led();
        printf("first contact: heard message_%d at %d dBm, SNR %s%d.%02d dB\n", ev->data[0] - 0x50,
               ev->rssi_dbm, snr_sign, snr_whole, snr_frac);
        break;
    case DEMO_HEARD_PAIRED:
        flash_led();
        printf("first contact: complete. Session started, as the %s, with ",
               demo.s[got.slot].role == TERN_INITIATOR ? "initiator" : "responder");
        print_address(got.peer);
        printf(". It is peer %d of %u, and where 'send' now goes.\n", got.slot + 1,
               (unsigned)demo_peers(&demo));
        /* If it took the place of an older session with the same peer. */
        pending_drop(got.slot, true);
        if (contacting && memcmp(contacting_peer, got.peer, TERN_ADDRESS_LEN) == 0) {
            contacting = false;
        }
        link_session_changed(&companion, got.peer);
        break;
    case DEMO_HEARD_FULL:
        printf("first contact: ");
        print_address(got.peer);
        printf(" made contact, but this board holds as many sessions as it can. 'peers' lists "
               "them, and 'drop <number>' ends one.\n");
        link_asked(&companion, board_now(), got.peer, TERN_C_ASKED_NO_ROOM, got.name, got.name_len);
        break;
    case DEMO_HEARD_REFUSED:
        printf("first contact: refused ");
        print_address(got.peer);
        printf(", which is not one of this board's peers or contacts. Save it as a contact, or "
               "type 'accept', to let it in, and have it try again.\n");
        link_asked(&companion, board_now(), got.peer, TERN_C_ASKED_NOT_CONTACT, got.name,
                   got.name_len);
        break;
    case DEMO_HEARD_FAILED:
        printf("first contact: a frame of the handshake failed its checks; abandoned\n");
        break;
    case DEMO_HEARD_UNPAIRED:
        printf("first contact: complete, but the session could not be saved to flash, so it "
               "was not started\n");
        break;
    case DEMO_HEARD_UNSAVED:
        printf("a message arrived, but the session could not be saved to flash, so it is not "
               "shown\n");
        break;
    case DEMO_HEARD_OTHER:
        printf("(a %u-byte frame for someone else, at %d dBm)\n", ev->len, ev->rssi_dbm);
        break;
    case DEMO_HEARD_FORGED:
        printf("(a frame with our tag that failed authentication, at %d dBm)\n", ev->rssi_dbm);
        break;
    case DEMO_HEARD_MALFORMED:
        printf("(a %u-byte frame that is not Tern's, at %d dBm)\n", ev->len, ev->rssi_dbm);
        break;
    }
    if (got.reply_len != 0 && !send_contact(got.reply, got.reply_len, routed.back) &&
        got.reply[0] == TERN_HDR_CONTACT_1 + 2) {
        contact_gave_up();
    }
    /* The acknowledgement goes back by a route, no quieter than the node the message came from
     * needs to hear it. With no route to the peer it is not sent: the peer sends again. */
    for (size_t i = 0; i < got.acks; i++) {
        if (!tern_forward_send(&forward, board_now(), demo_peer_id(&demo, got.ack_slot[i]),
                               got.ack[i], sizeof got.ack[i], false, routed.back)) {
            printf("(not acknowledged: no route back to the peer yet, or no room)\n");
        }
    }
}

static void heard(const struct tern_radio_event *ev) {
    uint8_t msg[TERN_UNICAST_MAX_PLAINTEXT + 1];
    heard_into(ev, msg);
    tern_wipe(msg, sizeof msg); /* a message's words, or an invite's group secret */
}

static void poll_radio(void) {
    struct tern_radio_event ev;
    int n = tern_radio_poll(&radio, &ev);
    if (n < 0) {
        printf("radio error %d\n", n);
        return;
    }
    if (n == 0) {
        return;
    }
    switch (ev.kind) {
    case TERN_RADIO_TX_DONE:
        transmitting = false;
        if (route_out) {
            tern_route_sent(&route, board_now());
            route_out = false;
            route_on_air = true;
        }
        if (flood_out) {
            tern_flood_sent(&flood, board_now(), flood_handle);
            flood_out = false;
            if (flood_own >= 0) {
                /* Gone, which is as much as a group message is ever known to be. */
                link_state(&companion, flooding[flood_own].id, TERN_C_SENT, 0, 0);
                flooding[flood_own].id = 0;
                flood_own = -1;
            }
        }
        if (forward_out) {
            tern_forward_sent(&forward, board_now(), forward_handle);
            forward_out = false;
            /* The answer is listened for before the forwarder's next frame goes: the radio
             * cannot hear while it sends, and a board with several messages waiting would
             * otherwise send the second over the acknowledgement of the first. */
            forward_retry = board_now() + forward_quiet;
        }
        tern_radio_receive(&radio);
        break;
    case TERN_RADIO_RX_DONE:
        frames_in++;
        heard_total += tern_lora_airtime(&cfg.mod, ev.len);
        if (bench) {
            if (ev.len == BEACON_LEN && memcmp(ev.data, beacon_text, sizeof beacon_text) == 0) {
                bench_ours++;
                bench_rssi += ev.rssi_dbm;
                bench_snr_cdb += ev.snr_cdb;
            } else {
                bench_others++;
                printf("other: %u bytes at %d dBm, SNR %d cB:", ev.len, ev.rssi_dbm, ev.snr_cdb);
                for (unsigned i = 0; i < ev.len && i < 24; i++) {
                    printf(" %02x", ev.data[i]);
                }
                printf("\n");
            }
            break;
        }
        heard(&ev);
        break;
    case TERN_RADIO_RX_ERROR:
        if (!bench) {
            printf("(a damaged frame)\n");
        }
        break;
    }
}

/* Gives up the handshake this board began, once the forwarder has sent its frame as often as it
 * may with no answer, and forgets a handshake another board began and left. */
static void poll_contact(void) {
    uint8_t hdr, tag[TERN_FORWARD_TAG];
    while (tern_forward_contact_failed(&forward, &hdr, tag)) {
        if (!contact_kept.kept || hdr != contact_kept.hdr ||
            memcmp(tag, contact_kept.tag, sizeof tag) != 0) {
            continue;
        }
        contact_kept.kept = false;
        printf("first contact: no answer to message_%d after %d tries; given up. Is the other "
               "board on, on the same radio settings, and in range or reached by a relay? "
               "'routes' shows whether there is a route to it.\n",
               hdr - 0x50, forward.config.retries + 1);
        contact_gave_up();
    }
    enum demo_tick ticked = demo_tick(&demo, board_now());
    if (ticked == DEMO_TICK_LAPSED) {
        printf("first contact: the board that began it went quiet; forgotten\n");
    } else if (ticked == DEMO_TICK_ENDED) {
        printf("session with ");
        print_address(demo.ended_peer);
        printf(" ended: older than a session lives. The next message makes contact again.\n");
        pending_drop(demo.ended_slot, true);
        link_session_changed(&companion, demo.ended_peer);
    }
}

/* The nonce drawn for the board's last group frame, so that the next is not the same. */
static uint8_t group_nonce_last[TERN_GROUP_NONCE];
static bool group_nonce_drawn;
/* The generator gave two bad nonces running: no more group frames until a restart. */
static bool group_nonce_failed;

/* Draws a nonce for a group frame (draft/groups.md, Sending, rule 1): one that is not the last
 * one drawn, nor eight equal bytes, either of which says the generator has failed. A bad one is
 * drawn again once; if that is bad too, the board writes no group frame until it restarts, which
 * seeds the generator again. */
static bool group_nonce(uint8_t nonce[TERN_GROUP_NONCE]) {
    const uint8_t *last = group_nonce_drawn ? group_nonce_last : NULL;
    for (int tries = 0; tries < 2 && !group_nonce_failed; tries++) {
        if (board_random(NULL, nonce, TERN_GROUP_NONCE) && tern_group_nonce_ok(last, nonce)) {
            memcpy(group_nonce_last, nonce, TERN_GROUP_NONCE);
            group_nonce_drawn = true;
            return true;
        }
    }
    if (!group_nonce_failed) {
        printf("the random number generator gave a bad nonce twice: no group frames until a "
               "restart\n");
    }
    group_nonce_failed = true;
    return false;
}

/* Hands the oldest message waiting to the forwarder, or says why it waits. A message to a node
 * this board has no session with starts first contact with it, once no handshake is under way. */
/* Seals a group message under a nonce drawn for it and hands it to the flooder, which sends it
 * once, when the board's allowance for its own floods and its airtime budget can pay. */
static void send_group(struct link_message *x) {
    static uint8_t frame[TERN_GROUP_MAX_FRAME];
    const struct tern_group *g = link_group_of(&companion, x);
    int place = -1;
    for (int i = 0; i < FLOODING; i++) {
        place = flooding[i].id == 0 && place < 0 ? i : place;
    }
    if (g == NULL) {
        link_state(&companion, x->id, TERN_C_NOT_DELIVERED, 0, 0); /* left since it was written */
        return;
    }
    if (place < 0 || board_now() < outgoing_retry) {
        link_state(&companion, x->id, TERN_C_WAITING, TERN_C_WAIT_RADIO, 0);
        return;
    }
    uint8_t nonce[TERN_GROUP_NONCE];
    uint32_t count;
    size_t len = x->text_len + TERN_GROUP_OVERHEAD;
    /* A count is spent whether or not the frame goes: the next is higher, which is all it must
     * be. */
    if (!group_nonce(nonce) || !link_group_count(&companion, &count) ||
        tern_group_seal(g, nonce, route.id, count, x->text, x->text_len, frame, sizeof frame) !=
            TERN_OK ||
        !tern_flood_send(&flood, board_now(), frame, len)) {
        outgoing_retry = board_now() + 1000000000LL; /* the flooder's room */
        return;
    }
    flooding[place].id = x->id;
    memcpy(flooding[place].nonce, nonce, sizeof nonce);
    tern_flood_id(frame, len, flooding[place].frame_id);
    link_taken(&companion, x->id);
}

/* Floods a position to a group, sealed with the flag `node` set, once the allowance for the
 * board's own floods would still hold a 255-byte frame of words after it (draft/positions.md,
 * "Words first"). Nothing answers it. */
static void send_group_position(const struct link_position_out *out) {
    static uint8_t frame[TERN_GROUP_MAX_FRAME];
    size_t len = out->len + TERN_GROUP_OVERHEAD;
    uint8_t nonce[TERN_GROUP_NONCE];
    uint32_t count;
    int place = -1;
    for (int i = 0; i < FLOODING; i++) {
        place = !positioning[i].on && place < 0 ? i : place;
    }
    if (place < 0 || !tern_flood_own_room(&flood, board_now(), len)) {
        return; /* asked again on the next poll: the allowance fills as time goes */
    }
    if (!group_nonce(nonce) || !link_group_count(&companion, &count) ||
        tern_group_seal_node(&companion.groups[out->place].g, nonce, route.id, count,
                             out->plaintext, out->len, frame, sizeof frame) != TERN_OK ||
        !tern_flood_send(&flood, board_now(), frame, len)) {
        outgoing_retry = board_now() + 1000000000LL; /* the flooder's room */
        return;
    }
    positioning[place].on = true;
    positioning[place].stopped = out->cell.precision == 0;
    positioning[place].place = out->place;
    memcpy(positioning[place].group, companion.groups[out->place].id, TERN_COMPANION_GROUP);
    tern_flood_id(frame, len, positioning[place].frame_id);
    link_position_sent(&companion, out, board_now());
    printf("position to the group \"%.*s\": %u bytes, precision %u\n",
           (int)companion.groups[out->place].name_len,
           (const char *)companion.groups[out->place].name, (unsigned)len,
           (unsigned)out->cell.precision);
}

/* Seals the position the link says is due, to a contact as a message for its node, which the
 * forwarder sends until it is acknowledged or given up, as it does a message; or to a group. */
static void send_position(void) {
    static uint8_t frame[TERN_FORWARD_FRAME_MAX];
    struct link_position_out out;
    if (board_now() < outgoing_retry || !link_position_next(&companion, board_now(), true, &out)) {
        return;
    }
    if (out.group) {
        send_group_position(&out);
        return;
    }
    struct pending *p = pending_free();
    int slot = demo_peer(&demo, out.address);
    if (p == NULL || slot < 0) {
        return; /* no room, or no session: a position does not begin first contact */
    }
    uint32_t counter = demo.s[slot].session.tx.next;
    if (demo_seal_node(&demo, slot, out.plaintext, out.len, frame) != DEMO_OK) {
        outgoing_retry = board_now() + 1000000000LL;
        return;
    }
    size_t len = out.len + TERN_UNICAST_OVERHEAD;
    if (pending_tagged(&frame[TERN_FORWARD_HEAD]) != NULL ||
        !tern_forward_send(&forward, board_now(), demo_peer_id(&demo, slot), frame, len, true,
                           INT8_MIN)) {
        outgoing_retry = board_now() + 1000000000LL; /* sealed again when next due */
        return;
    }
    *p = (struct pending){
        .id = PENDING_POSITION, .counter = counter, .slot = slot, .at = board_now()};
    memcpy(p->tag, &frame[TERN_FORWARD_HEAD], TERN_FORWARD_TAG);
    memcpy(p->to, out.address, TERN_ADDRESS_LEN);
    link_position_sent(&companion, &out, board_now());
    printf("position #%lu to share: %u bytes, precision %u\n", (unsigned long)counter,
           (unsigned)len, (unsigned)out.cell.precision);
}

static void poll_outgoing(void) {
    struct link_message *x = link_outgoing(&companion);
    if (x == NULL) {
        send_position(); /* words first */
        return;
    }
    if (x->kind == LINK_KIND_GROUP) {
        send_group(x);
        return;
    }
    /* No session, or one to start again (draft/unicast-security.md, "Starting again"): first
     * contact makes one, in the old one's place if there is one. */
    int has = demo_peer(&demo, x->address);
    if (has < 0 || demo_restart(&demo, has)) {
        link_state(&companion, x->id, TERN_C_WAITING, TERN_C_WAIT_SESSION, 0);
        bool idle = demo.h.phase == DEMO_IDLE || demo.h.phase == DEMO_ANSWERED;
        if (!idle) {
            return;
        }
        uint8_t frame[TERN_CONTACT_MAX_FRAME];
        size_t len;
        enum demo_result r = demo_contact(&demo, x->address, board_now(), frame, &len);
        if (r != DEMO_OK) {
            printf("no contact made: %s\n", result_text(r));
            link_state(&companion, x->id, TERN_C_NOT_DELIVERED, 0, 0);
            return;
        }
        contacting = true;
        memcpy(contacting_peer, x->address, TERN_ADDRESS_LEN);
        if (!send_contact(frame, len, INT8_MIN)) {
            contact_gave_up();
        }
        return;
    }
    struct pending *p = pending_free();
    if (p == NULL) {
        /* As many of this board's messages are on their way as it keeps track of. */
        link_state(&companion, x->id, TERN_C_WAITING, TERN_C_WAIT_RADIO, 0);
        return;
    }
    if (board_now() < outgoing_retry) {
        return;
    }
    bool gone;
    if (hand_over(x, p, &gone)) {
        link_taken(&companion, x->id);
    } else if (gone) {
        link_state(&companion, x->id, TERN_C_NOT_DELIVERED, 0, 0);
    } else {
        outgoing_retry = board_now() + 1000000000LL; /* the forwarder's room, or the flash */
    }
}

static uint32_t duty_wait_ms(tern_time now);

/* Works out own_waits: how long each of this board's own frames waiting will wait for the budget,
 * and how long the longest frame would for the region's limit. */
static void budget_waits(tern_time now) {
    struct tern_airtime_waiting w[OWN_WAITING];
    size_t n = tern_forward_own_waiting(&forward, w, own_waits.handle, FORWARD_SLOTS);
    own_waits.forward_n = n;
    n += tern_flood_own_waiting(&flood, w + n, own_waits.handle + n, OWN_WAITING - n);
    own_waits.n = n;
    tern_airtime_waits(&budget, &flood.own, now, w, n, own_waits.wait_s);
    if (own_waits.region_at < 0 || now < own_waits.region_at ||
        now - own_waits.region_at >= 1000000000LL) {
        own_waits.region_s = (duty_wait_ms(now) + 999) / 1000;
        own_waits.region_at = now;
    }
}

/* How long the budget holds the message of this board's with this tag, in seconds: 0 if it is not
 * waiting to go, or could go now. */
static uint16_t forward_wait_s(const uint8_t tag[TERN_FORWARD_TAG]) {
    for (size_t k = 0; k < own_waits.forward_n; k++) {
        const struct tern_forward_slot *s = &forward.slot[own_waits.handle[k]];
        if (tern_forward_message(s->frame[0]) &&
            memcmp(s->frame + TERN_FORWARD_HEAD, tag, TERN_FORWARD_TAG) == 0) {
            return own_waits.wait_s[k];
        }
    }
    return 0;
}

/* The same, for the group frame with this id. */
static uint16_t flood_wait_s(const uint8_t id[TERN_FLOOD_ID]) {
    for (size_t k = own_waits.forward_n; k < own_waits.n; k++) {
        if (memcmp(flood.slot[own_waits.handle[k]].id, id, TERN_FLOOD_ID) == 0) {
            return own_waits.wait_s[k];
        }
    }
    return 0;
}

/* Why a message of this board's for the peer in that session's slot is not yet delivered, as far
 * as the board can name it, and how many seconds it will wait, 0 if the board cannot say:
 * `budget_s` is how long the airtime budget holds it. With a route, of the region's limit and the
 * budget, the one that lets it go later (draft/airtime.md, "What a client is told"). */
static uint8_t pending_reason(int slot, uint16_t budget_s, uint16_t *wait) {
    uint32_t next;
    uint16_t metric;
    bool routed = tern_route_next(&route, demo_peer_id(&demo, slot), &next, &metric);
    *wait = 0;
    if (routed && own_waits.region_s == 0 && budget_s == 0) {
        return TERN_C_WAIT_UNNAMED;
    }
    return tern_airtime_reason(routed, true, own_waits.region_s, budget_s, wait);
}

/* Sends what the forwarder has to send: this board's messages and acknowledgements, and frames it
 * passes on. A frame it hands over is the forwarder's still: once it has gone, or if it cannot go
 * now, the forwarder is told, and keeps count of the tries itself. */
static void poll_forward(void) {
    static uint8_t frame[TERN_FORWARD_FRAME_MAX];
    tern_time now = board_now();
    uint8_t tag[TERN_FORWARD_TAG];
    uint32_t traced_to;
    bool began;
    while (tern_forward_trace_failed(&forward, tag, &traced_to, &began)) {
        int i = trace_tagged(tag);
        if (i >= 0) {
            printf("trace #%lu to %08lx: %s\n", (unsigned long)traces[i].id,
                   (unsigned long)traces[i].to,
                   began ? "not answered" : "not begun: no route to it was found");
            link_traced(&companion, traces[i].id, traces[i].to,
                        began ? TERN_C_TRACED_UNANSWERED : TERN_C_TRACED_NOT_BEGUN, 0, 0, 0, NULL,
                        0);
            traces[i].id = 0;
        }
    }
    for (int i = 0; i < LINK_TRACES; i++) {
        /* Told once, after the link's QUEUED: waiting, and why. */
        uint32_t next;
        uint16_t metric;
        if (traces[i].id != 0 && !traces[i].told) {
            traces[i].told = true;
            link_state(&companion, traces[i].id, TERN_C_WAITING,
                       tern_route_next(&route, traces[i].to, &next, &metric) ? TERN_C_WAIT_UNNAMED
                                                                             : TERN_C_WAIT_ROUTE,
                       0);
        }
    }
    while (tern_forward_failed(&forward, tag)) {
        struct pending *p = pending_tagged(tag);
        if (p != NULL) {
            demo_given_up(&demo, p->slot); /* two in a row, and the session starts again */
            printf("not delivered #%lu: no acknowledgement, having gone %u time%s. Is the other "
                   "board on and in range? 'routes' shows whether there is a route to it.\n",
                   (unsigned long)p->counter, p->goes, p->goes == 1 ? "" : "s");
            if (p->id == PENDING_POSITION) {
                link_position_done(&companion, p->to);
            } else if (p->id == PENDING_SLEEP) {
                sleep_tell_retry = now + TERN_S(60); /* and then told again */
            } else {
                link_state(&companion, p->id, TERN_C_NOT_DELIVERED, 0, 0);
            }
            p->id = 0;
        }
    }
    budget_waits(now);
    for (int i = 0; i < PENDING; i++) {
        if (pending[i].id == PENDING_POSITION || pending[i].id == PENDING_SLEEP) {
            continue; /* not a message: nothing to tell of it */
        }
        if (pending[i].id != 0 && !link_wanted(&companion, pending[i].id)) {
            /* An invite whose group was left since it was handed over: the forwarder lets go of
             * it as if it had been acknowledged, and it is not sent again. */
            (void)tern_forward_acked(&forward, pending[i].tag);
            pending[i].id = 0;
        }
        if (pending[i].id != 0) {
            uint16_t wait;
            uint8_t reason = pending_reason(pending[i].slot, forward_wait_s(pending[i].tag), &wait);
            link_state(&companion, pending[i].id, TERN_C_WAITING, reason, wait);
        }
    }
    if (transmitting || now < forward_retry || now < tern_forward_due(&forward) || held()) {
        return;
    }
    int8_t dbm;
    enum tern_forward_kind kind;
    size_t len = tern_forward_poll(&forward, now, frame, &dbm, &kind, &forward_handle);
    if (len == 0) {
        return;
    }
    /* The forwarder keeps to the budget itself: a frame of this board's waits for it there, and
     * one passed on that it cannot pay for is dropped there. Not offered to the radio if the
     * region's limit would refuse it: it goes back to the forwarder, and is asked for again a
     * second on. */
    tern_time air = 0;
    if (tern_forward_wanted(&forward, forward_handle) &&
        tern_duty_allows(&duty, now, tern_lora_airtime(&cfg.mod, (uint32_t)len))) {
        air = transmit_at(frame, len, dbm);
    }
    if (air == 0) {
        tern_forward_withdrawn(&forward, now, forward_handle);
        forward_retry = now + 1000000000LL;
        return;
    }
    forward_out = true;
    /* The answer waits up to JITTER airtimes of itself and then takes its own: the same frame
     * passed on, or an acknowledgement, which is shorter. */
    forward_quiet = (forward.config.jitter + 1) * air;
    struct pending *p = kind == TERN_FORWARD_OWN ? pending_tagged(&frame[TERN_FORWARD_HEAD]) : NULL;
    if (p != NULL) {
        const struct link_message *x = NULL;
        for (size_t i = 0; i < LINK_MESSAGES; i++) {
            x = companion.messages[i].used && companion.messages[i].id == p->id
                    ? &companion.messages[i]
                    : x;
        }
        p->goes += p->goes < UINT8_MAX;
        p->via = (uint32_t)frame[3] << 24 | (uint32_t)frame[4] << 16 | (uint32_t)frame[5] << 8 |
                 frame[6];
        p->air_ms = p->air_ms ? p->air_ms : now_ms();
        /* Words are shown; what managing sends is bytes, and named instead. */
        bool words = x != NULL && link_for_user(x->kind);
        if (words) {
            link_route(&companion,
                       &(struct link_route){.id = p->id, .via = p->via, .goes = p->goes});
        }
        const char *what = x == NULL                     ? ""
                           : x->kind == LINK_KIND_MANAGE ? "a request to manage a node"
                           : x->kind == LINK_KIND_ANSWER ? "an answer to an owner"
                           : x->kind == LINK_KIND_NOTICE ? "a notice that the owners changed"
                                                         : "";
        const char *quote = words || x == NULL ? "\"" : "";
        printf("sent #%lu%s %s%.*s%s%s: %u bytes at %d dBm by %02x%02x%02x%02x, %lld.%03lld ms on "
               "the air\n",
               (unsigned long)p->counter, p->goes > 1 ? " again" : "", quote,
               words ? (int)x->text_len : 0, words ? (const char *)x->text : "", quote, what,
               (unsigned)len, dbm, frame[3], frame[4], frame[5], frame[6],
               (long long)(air / 1000000), (long long)(air / 1000 % 1000));
    } else if (kind == TERN_FORWARD_OWN && frame[0] == TERN_HDR_TRACE) {
        int i = trace_tagged(&frame[TERN_FORWARD_HEAD]);
        if (i >= 0 && traces[i].air_ms == 0) {
            traces[i].air_ms = now_ms();
        }
        printf("trace #%lu sent to %08lx by %02x%02x%02x%02x, at %d dBm\n",
               i >= 0 ? (unsigned long)traces[i].id : 0ul,
               (unsigned long)(i >= 0 ? traces[i].to : 0), frame[3], frame[4], frame[5], frame[6],
               dbm);
    } else if (kind == TERN_FORWARD_OWN && frame[0] == TERN_HDR_TRACE_ANSWER) {
        printf("answered a trace from %02x%02x%02x%02x, by %02x%02x%02x%02x, at %d dBm\n", frame[7],
               frame[8], frame[9], frame[10], frame[3], frame[4], frame[5], frame[6], dbm);
    } else if (kind == TERN_FORWARD_OWN && tern_forward_contact(frame[0])) {
        printf("first contact: sent message_%d, %u bytes at %d dBm by %02x%02x%02x%02x\n",
               frame[0] - 0x50, (unsigned)len, dbm, frame[3], frame[4], frame[5], frame[6]);
    } else if (kind == TERN_FORWARD_RELAY) {
        printf("passed on a %u-byte frame for %02x%02x%02x%02x by %02x%02x%02x%02x, at %d dBm\n",
               (unsigned)len, frame[7], frame[8], frame[9], frame[10], frame[3], frame[4], frame[5],
               frame[6], dbm);
    }
}

/* Sends what the flooder has to send: this board's group messages, and frames for every node
 * that it passes on. A frame of its own waits for the board's allowance and its budget, and the
 * client is told so; one to pass on that either cannot pay for is dropped by the flooder. */
/* The board's presence card: what poll_card() keeps, and poll_flood() tells it when one goes. */
static bool card_sent;                 /* one has gone since the board started */
static tern_time card_last;            /* when */
static tern_time card_next;            /* when the next is due, or 0 for not yet drawn */
static bool card_pending;              /* one is with the flooder, not yet on the air */
static uint8_t card_id[TERN_FLOOD_ID]; /* and its id */
static tern_time card_answer_at;       /* when a card answering an ask goes, or 0 for none */
/* Asking for cards (draft/cards.md, "Asking"): an ask waits for the air; one has been asked for
 * since the board started, and when the last was. */
static bool ask_due, asked;
static tern_time asked_at;
static void card_went(tern_time now);

static void poll_flood(void) {
    static uint8_t frame[TERN_FLOOD_FRAME_MAX];
    tern_time now = board_now();
    /* A group message whose group was left since it was handed over is not to go. */
    for (int i = 0; i < FLOODING; i++) {
        if (flooding[i].id != 0 && !link_wanted(&companion, flooding[i].id)) {
            (void)tern_flood_cancel(&flood, now, flooding[i].frame_id);
            if (flood_own != i) {
                flooding[i].id = 0; /* one on the air is let go of when it has gone */
            }
        }
    }
    /* A position whose group was left, or is no longer shared with, is not to go. */
    for (int i = 0; i < FLOODING; i++) {
        if (positioning[i].on &&
            !link_group_position_wanted(&companion, positioning[i].place, positioning[i].group,
                                        positioning[i].stopped)) {
            (void)tern_flood_cancel(&flood, now, positioning[i].frame_id);
            positioning[i].on = false;
        }
    }
    /* How busy the radio has been, for a relay to pass fewer on by: what it sent and what it
     * received whole. A frame it lost part-way is not counted, the radio not saying how long it
     * was. */
    tern_flood_radio(&flood, now, air_total + heard_total);
    tern_route_busy(&route, flood.busy);
    tern_time due = tern_flood_due(&flood);
    budget_waits(now);
    for (int i = 0; i < FLOODING; i++) {
        if (flooding[i].id != 0 && flood_own != i && link_wanted(&companion, flooding[i].id)) {
            uint16_t budget_s = flood_wait_s(flooding[i].frame_id), wait = 0;
            uint8_t reason = TERN_C_WAIT_UNNAMED;
            if (budget_s != 0 || own_waits.region_s != 0) {
                reason = tern_airtime_reason(true, true, own_waits.region_s, budget_s, &wait);
            }
            link_state(&companion, flooding[i].id, TERN_C_WAITING, reason, wait);
        }
    }
    if (transmitting || now < flood_retry || now < due || held()) {
        return;
    }
    int8_t dbm;
    enum tern_flood_kind kind;
    size_t len = tern_flood_poll(&flood, now, frame, &dbm, &kind, &flood_handle);
    if (len == 0) {
        return;
    }
    tern_time air = 0;
    if (tern_flood_wanted(&flood, flood_handle) &&
        tern_duty_allows(&duty, now, tern_lora_airtime(&cfg.mod, (uint32_t)len))) {
        air = transmit_at(frame, len, dbm);
    }
    if (air == 0) {
        /* A frame of this board's goes back to wait; one to pass on is let go. */
        tern_flood_withdrawn(&flood, now, flood_handle);
        flood_retry = now + 1000000000LL;
        return;
    }
    flood_out = true;
    if (kind == TERN_FLOOD_RELAY) {
        printf("passed on a %u-byte frame for every node, at %d dBm\n", (unsigned)len, dbm);
        return;
    }
    uint8_t id[TERN_FLOOD_ID];
    tern_flood_id(frame, len, id);
    if (card_pending && memcmp(card_id, id, TERN_FLOOD_ID) == 0) {
        card_went(now);
    }
    for (int i = 0; i < FLOODING; i++) {
        if (positioning[i].on && memcmp(positioning[i].frame_id, id, TERN_FLOOD_ID) == 0) {
            positioning[i].on = false; /* on the air: nothing more to let go of */
        }
    }
    for (int i = 0; i < FLOODING; i++) {
        if (flooding[i].id != 0 &&
            memcmp(flooding[i].nonce, frame + TERN_FLOOD_HEAD, TERN_GROUP_NONCE) == 0) {
            printf("sent to a group: %u bytes at %d dBm, %lld.%03lld ms on the air\n",
                   (unsigned)len, dbm, (long long)(air / 1000000), (long long)(air / 1000 % 1000));
            flood_own = i; /* said to be sent once the radio says it has gone */
        }
    }
}

/* --- The board's presence card (draft/cards.md, "Sending") -------------------------------------
 *
 * None until a client turns cards on; the first then, and each next between CARD_EVERY / 2 and
 * 3 CARD_EVERY / 2 after the last, drawn afresh each time. Turning cards off and on again, or
 * changing the name, sends one no sooner than CARD_EVERY / 2 after the last, so that no client
 * makes the board send them more often. A card's number is one more than the last, kept in flash
 * before the card goes, so a restart never sends one again. */

#define CARD_RETRY TERN_S(60) /* after flash or the flooder said no */

/* Cards were turned off, or renamed: a card still waiting for the air is let go of, so that none
 * goes with cards off or with the old name, and the next is drawn again. */
static void card_changed(void) {
    if (card_pending) {
        (void)tern_flood_cancel(&flood, board_now(), card_id);
        card_pending = false;
    }
    card_next = 0;
    card_answer_at = 0;
}

/* The board's card went on the air: the next is drawn from now. */
static void card_went(tern_time now) {
    uint32_t r = 0;
    (void)board_random(NULL, (uint8_t *)&r, sizeof r);
    card_pending = false;
    card_sent = true;
    card_last = now;
    card_next = now + TERN_CARD_EVERY / 2 + (tern_time)(r % 1000001u) * (TERN_CARD_EVERY / 1000000);
}

static void poll_card(void) {
    static uint8_t frame[TERN_CARD_MAX];
    tern_time now = board_now();
    if (!settings.cards) {
        card_next = 0;
        return;
    }
    if (card_pending) {
        return; /* one at a time: the next is drawn when this one goes */
    }
    if (card_next == 0) {
        tern_time soonest = card_sent ? card_last + TERN_CARD_EVERY / 2 : now;
        card_next = soonest > now ? soonest : now;
    }
    /* An answer to an ask goes as a card of hops 0, heard only in earshot, as the ask was; a card
     * due anyway answers it too. */
    bool answer = card_answer_at != 0 && now >= card_answer_at && now < card_next;
    if (now < card_next && !answer) {
        return;
    }
    uint32_t number = 0;
    (void)store_load(NULL, "card", &number, sizeof number);
    number++;
    size_t len =
        tern_card_write(&demo.id, number, settings.card_name, settings.card_name_len, frame);
    if (len == 0 || !store_save(NULL, "card", &number, sizeof number) ||
        !tern_flood_send_hops(&flood, now, frame, len, answer ? 0 : TERN_CARD_HOPS)) {
        card_next = answer ? card_next : now + CARD_RETRY;
        card_answer_at = answer ? now + CARD_RETRY : card_answer_at;
        return;
    }
    card_answer_at = 0;
    card_pending = true;
    tern_flood_id(frame, len, card_id);
    printf("card %lu waits for the air: %u bytes%s\n", (unsigned long)number, (unsigned)len,
           answer ? ", answering an ask, for those in earshot" : "");
}

/* An ask for cards heard (draft/cards.md, "Asking"): anything else that starts with its byte is
 * not one. With cards on, a card answers it at a random time within ASK_SPREAD, unless one went
 * less than CARD_SOON ago or one is waiting to go. */
static void heard_ask(const struct tern_radio_event *ev) {
    tern_time now = board_now();
    if (!tern_card_ask(ev->data, ev->len)) {
        return;
    }
    if (!settings.cards) {
        printf("an ask for cards heard, at %d dBm: cards are off, so not answered\n", ev->rssi_dbm);
        return;
    }
    if (!tern_card_answers(card_sent, card_last, card_pending || card_answer_at != 0, now)) {
        printf("an ask for cards heard, at %d dBm: not answered, %s\n", ev->rssi_dbm,
               card_sent && now - card_last < TERN_CARD_SOON
                   ? "a card having gone in the last 15 minutes"
                   : "a card waiting to go");
        return;
    }
    uint32_t r = 0;
    (void)board_random(NULL, (uint8_t *)&r, sizeof r);
    card_answer_at = now + 1 + (tern_time)(r % 1000001u) * (TERN_CARD_ASK_SPREAD / 1000000);
    printf("an ask for cards heard, at %d dBm: a card answers it in %lld s\n", ev->rssi_dbm,
           (long long)((card_answer_at - now) / TERN_S(1)));
}

/* LOOK, and the console's 'look': an ask, unless one was asked for within ASK_GAP. */
static uint8_t link_look(void *ctx) {
    (void)ctx;
    tern_time now = board_now();
    if (!tern_card_may_ask(asked, asked_at, now)) {
        return TERN_C_ERR_TOO_SOON;
    }
    asked = true;
    asked_at = now;
    ask_due = true;
    return 0;
}

/* The ask goes as a frame of the board's own (draft/airtime.md): it waits for the budget's own
 * part and the region's limit, and for a radio that is not receiving. */
static void poll_ask(void) {
    static const uint8_t frame[1] = {TERN_CARD_ASK};
    tern_time now = board_now(), air = tern_lora_airtime(&cfg.mod, sizeof frame);
    if (!ask_due || transmitting || route_out || flood_out || forward_out ||
        !tern_airtime_pays(&budget, now, TERN_CARD_ASK, true, air) ||
        !tern_duty_allows(&duty, now, air) || held()) {
        return;
    }
    if (transmit(frame, sizeof frame) == 0) {
        return; /* tried again on the next turn */
    }
    tern_airtime_charge(&budget, now, TERN_CARD_ASK, true, air);
    ask_due = false;
    printf("asked the nodes in earshot for their cards: those with cards on answer within %d s\n",
           (int)(TERN_CARD_ASK_SPREAD / TERN_S(1)));
}

/* Sends what the router has to send: its announces, and its requests for routes. A frame the
 * router has handed over is its only copy, and what it said is counted as said - a retraction as
 * one of its three - so the frame is kept until it has gone, and the router is not asked for
 * another while the region's limit would refuse one. */
static void poll_route(void) {
    tern_time now = board_now();
    if (transmitting) {
        return;
    }
    if (route_len == 0) {
        if (now < tern_route_due(&route) ||
            !tern_duty_allows(&duty, now, tern_lora_airtime(&cfg.mod, TERN_ROUTE_FRAME_MAX))) {
            return;
        }
        /* Numbers are stored ahead only once something is due, and only one until something has
         * gone on the air, so that a board restarting over and over without sending uses up at
         * most one a restart. */
        if (route_on_air ? tern_route_numbers_left(&route) < NUMBER_SAVE / 2
                         : tern_route_numbers_left(&route) == 0) {
            uint16_t kept = (uint16_t)(route.number + (route_on_air ? NUMBER_SAVE : 1));
            if (store_save(NULL, "number", &kept, sizeof kept)) {
                tern_route_kept(&route, kept);
            }
        }
        route_len = tern_route_poll(&route, now, route_frame, &route_dbm);
        route_retry = 0;
    }
    if (route_len == 0 || now < route_retry) {
        return;
    }
    /* The frame waits while the seq it may carry is not yet stored, and the store is tried again a
     * second on. */
    if (!keep_seq()) {
        route_retry = now + 1000000000LL;
        return;
    }
    if (!tern_duty_allows(&duty, now, tern_lora_airtime(&cfg.mod, (uint32_t)route_len)) || held()) {
        return;
    }
    if (transmit_at(route_frame, route_len, route_dbm) != 0) {
        route_out = true;
        route_len = 0;
    } else {
        route_retry = now + 1000000000LL; /* the radio, or the flash: not every turn of the loop */
    }
}

/* --- Sleeping (draft/sleeping.md, doze.h) ----------------------------------------------------- */

/* The wake this board sleeps for, as a leaf, in a promise's code: 0 if it listens all the time. */
static uint16_t own_wake(void) { return route.config.relay ? 0 : route.config.sleep_wake; }

/* A frame on the air, or one about to be: the radio is needed now. */
static bool radio_busy(void) {
    return transmitting || route_out || flood_out || forward_out || route_len != 0 || bench ||
           beacon_running || ask_due;
}

/* The soonest the router, the forwarder or the flooder wants the radio. */
static tern_time radio_due(void) {
    if (ask_due) {
        return 0; /* at once */
    }
    tern_time t = tern_route_due(&route), f = tern_forward_due(&forward);
    t = f < t ? f : t;
    f = tern_flood_due(&flood);
    return f < t ? f : t;
}

static void radio_doze(tern_time now, tern_time until) {
    board_radio_doze();
    power_now = POWER_UNSET; /* its settings are lost asleep */
    doze_begin(&doze, now, until);
}

/* Wakes the radio: reset, set up again and listening. One that will not is left awake, and after
 * DOZE_FAILURES of those is never put to sleep again until the board restarts. */
static void radio_wake(void) {
    tern_time now = board_now();
    int err = board_radio_wake();
    doze_end(&doze, now);
    if (err == TERN_OK) {
        err = tern_radio_configure(&radio, &cfg);
    }
    if (err == TERN_OK) {
        err = tern_radio_receive(&radio);
    }
    if (err == TERN_OK) {
        power_now = cfg.tx_power_dbm;
        return;
    }
    doze.failures++;
    printf("the radio did not wake from its sleep (error %d)%s\n", err,
           doze.failures >= DOZE_FAILURES ? ": it is left on from now" : "");
}

/* A sleeping leaf's radio: put to sleep when the core says nothing is listened for and the gap
 * is worth it, and woken in time for what is next, or at once when there is something to send or
 * the board no longer sleeps. */
static void poll_doze(void) {
    tern_time now = board_now(), until, wake_at = INT64_MAX;
    bool sleeping = tern_route_sleeping(&route, NULL) && !bench;
    if (doze.dozing) {
        if (doze_wake_now(&doze, now, radio_due(), sleeping)) {
            radio_wake();
        }
        return;
    }
    if (!sleeping) {
        return;
    }
    bool may = tern_forward_may_sleep(&forward, now, &wake_at);
    if (doze_should(&doze, now, may, wake_at, tern_flood_due(&flood), radio_busy(), &until)) {
        radio_doze(now, until);
    }
}

/* A sleeping leaf's polls, said on the console as they go: whether its keeper answered, how many
 * frames the answer said it holds, and how many came while it listened. One line or two each wake,
 * so that a frame the keeper handed over and the leaf missed can be told from one never sent. */
static void poll_watch(void) {
    static bool waiting, listening;
    static uint8_t misses, held;
    if (!route.sleeping) {
        waiting = listening = false;
        return;
    }
    if (route.poll_waiting && !waiting) {
        misses = route.poll_misses;
    }
    if (waiting && !route.poll_waiting) {
        if (route.poll_misses > misses) {
            printf("poll %u: no answer from %08lx (%u in a row)\n", (unsigned)route.poll_id,
                   (unsigned long)route.keeper, (unsigned)route.poll_misses);
        } else {
            held = route.poll_held;
            printf("poll %u: answered by %08lx, %u frame%s held\n", (unsigned)route.poll_id,
                   (unsigned long)route.keeper, (unsigned)held, held == 1 ? "" : "s");
            listening = held != 0;
        }
    }
    waiting = route.poll_waiting;
    if (listening && route.listen_until != INT64_MAX && board_now() >= route.listen_until) {
        listening = false;
        printf("poll %u: listened, %u of %u held frame%s came%s\n", (unsigned)route.poll_id,
               (unsigned)route.poll_got, (unsigned)held, held == 1 ? "" : "s",
               route.poll_got < held ? ": the rest at the next poll" : "");
    }
}

/* Tells each peer how long this board sleeps (draft/sleeping.md, "Telling the source"), one at a
 * time, whenever what it last had acknowledged is not what it is now: when it begins to sleep,
 * changes its wake, or stops. Its sessions answer copies and keep proofs as long as it and each
 * peer sleep, said again each second for a session made since. */
static void poll_sleep_tell(void) {
    static uint8_t frame[TERN_UNICAST_OVERHEAD + TERN_SLEEP_CONTENT_LEN];
    tern_time now = board_now();
    uint16_t wake = own_wake();
    if (sleep_sessions_at == 0 || now - sleep_sessions_at >= TERN_S(1)) {
        sleep_sessions_at = now;
        for (int i = 0; i < DEMO_PEERS; i++) {
            if (demo.s[i].role != 0) {
                tern_session_sleep(&demo.s[i].session, wake, peer_wake[i]);
            }
        }
    }
    if (now < sleep_tell_retry || now < outgoing_retry) {
        return;
    }
    for (int i = 0; i < PENDING; i++) {
        if (pending[i].id == PENDING_SLEEP) {
            return; /* one on its way */
        }
    }
    int slot = -1;
    for (int i = 0; i < DEMO_PEERS && slot < 0; i++) {
        slot = demo.s[i].role != 0 && wake_told[i] != wake ? i : -1;
    }
    struct pending *p = pending_free();
    if (slot < 0 || p == NULL) {
        return;
    }
    uint8_t content[TERN_SLEEP_CONTENT_LEN];
    uint32_t counter = demo.s[slot].session.tx.next;
    (void)tern_sleep_content_write(wake, content);
    if (demo_seal_node(&demo, slot, content, sizeof content, frame) != DEMO_OK ||
        pending_tagged(&frame[TERN_FORWARD_HEAD]) != NULL ||
        !tern_forward_send(&forward, now, demo_peer_id(&demo, slot), frame, sizeof frame, true,
                           INT8_MIN)) {
        sleep_tell_retry = now + TERN_S(5);
        return;
    }
    *p = (struct pending){
        .id = PENDING_SLEEP, .counter = counter, .slot = slot, .at = now, .wake = wake};
    memcpy(p->tag, &frame[TERN_FORWARD_HEAD], TERN_FORWARD_TAG);
    memcpy(p->to, demo.s[slot].peer, TERN_ADDRESS_LEN);
    printf("telling peer %d that this board %s\n", slot + 1,
           wake != 0 ? "sleeps" : "no longer sleeps");
}

/* 'sleep': what sleeping is set to, and what the radio has done. */
static void sleep_status(void) {
    tern_time now = board_now();
    uint32_t keeper = 0;
    bool asleep = tern_route_sleeping(&route, &keeper);
    uint16_t wake = route.config.sleep_wake;
    const struct tern_forward_counts *fc = &forward.counts;
    if (route.config.relay) {
        printf("sleep: a relay, which never sleeps. It keeps the sleeping leaves that name it: "
               "%s; held %lu frames for them, handed %lu over, dropped %lu for want of room and "
               "%lu held too long\n",
               forward.kept_cap != 0 ? "it has room for their frames" : "IT HAS NO ROOM for them",
               (unsigned long)fc->held, (unsigned long)fc->handed, (unsigned long)fc->held_full,
               (unsigned long)fc->held_late);
    } else if (wake == 0) {
        printf("sleep: off: this leaf listens all the time. 'sleep on <seconds> [listen]' turns it "
               "on, waking at least every %u to %u s\n",
               TERN_SLEEP_WAKE_MIN_S, TERN_SLEEP_WAKE_MAX_S);
    } else {
        printf("sleep: on, polling its keeper at least every %lu s and listening %u s after each "
               "poll\n",
               (unsigned long)tern_sleep_wake_s(wake), (unsigned)route.config.sleep_listen_s);
        if (asleep) {
            printf("asleep, kept by %08lx: next poll in %lld s, %u poll%s in a row unanswered "
                   "(%u gives it up)\n",
                   (unsigned long)keeper,
                   (long long)(route.poll_at > now ? (route.poll_at - now) / 1000000000LL : 0),
                   (unsigned)route.poll_misses, route.poll_misses == 1 ? "" : "s",
                   (unsigned)TERN_SLEEP_POLL_TRIES);
        } else if (route.starting) {
            printf("not asleep: it is still starting\n");
        } else {
            uint32_t relay = 0;
            tern_time until = 0;
            if (tern_route_resting(&route, now, &relay, &until)) {
                /* Relays on firmware before sleeping leaves do not answer polls (draft/sleeping.md,
                 * "A relay that does not keep"): it listens meanwhile. */
                printf("not asleep: no relay answers polls; trying %08lx again in %lld s\n",
                       (unsigned long)relay, (long long)((until - now) / 1000000000LL));
            } else {
                printf("not asleep: it waits for a keeper, a relay it hears with the link up both "
                       "ways\n");
            }
        }
    }
    uint32_t on = doze_on_permille(&doze, now);
    printf("radio: %s; on %lu.%lu%% of the %lld s since it started, asleep %lld s in %lu "
           "sleeps\n",
           doze.dozing ? "asleep now" : "on now", (unsigned long)(on / 10),
           (unsigned long)(on % 10), (long long)((now - doze.started) / 1000000000LL),
           (long long)(doze_off(&doze, now) / 1000000000LL), (unsigned long)doze.dozes);
    for (int i = 0; i < DEMO_PEERS; i++) {
        if (demo.s[i].role == 0) {
            continue;
        }
        printf("peer %d: %s; it %s\n", i + 1,
               wake_told[i] == own_wake() ? "told how this board sleeps" : "not yet told",
               peer_wake[i] != 0 ? "sleeps" : "listens, as far as it has said");
    }
}

/* 'sleep', 'sleep on <seconds> [listen]' and 'sleep off'. Kept with the settings. */
static void sleep_command(const char *rest) {
    struct settings next = settings;
    uint16_t wake = 0;
    uint8_t listen = 0;
    if (rest[0] == '\0') {
        sleep_status();
        return;
    }
    if (strncmp(rest, " on ", 4) == 0) {
        if (route.config.relay) {
            printf("not on: this board is a relay, and a relay never sleeps\n");
            return;
        }
        if (!doze_parse(&rest[4], &wake, &listen)) {
            printf("sleep on <seconds> [listen]: a wake from %u to %u s, and a listen after each "
                   "poll from %u to 255 s, %u if not given\n",
                   TERN_SLEEP_WAKE_MIN_S, TERN_SLEEP_WAKE_MAX_S, TERN_SLEEP_LISTEN_MIN_S,
                   TERN_SLEEP_LISTEN_MIN_S);
            return;
        }
    } else if (strcmp(rest, " off") != 0) {
        printf("sleep, sleep on <seconds> [listen], sleep off\n");
        return;
    } else {
        listen = route.config.sleep_listen_s; /* kept for when it sleeps again */
    }
    next.sleep = doze_setting(wake, listen);
    if (!store_save(NULL, "settings", &next, sizeof next)) {
        printf("not saved: the flash refused it\n");
        return;
    }
    settings = next;
    tern_route_sleep_set(&route, wake, listen);
    sleep_tell_retry = 0;
    sleep_sessions_at = 0;
    link_sleep_news(&companion);
    sleep_status();
}

/* --- The bench -------------------------------------------------------------------------------- */

/* Sets the radio up again after a change to cfg, and listens. */
static bool bench_configure(void) {
    int err = tern_radio_configure(&radio, &cfg);
    power_now = err == TERN_OK ? cfg.tx_power_dbm : POWER_UNSET;
    if (err == TERN_OK) {
        err = tern_radio_receive(&radio);
    }
    if (err != TERN_OK) {
        printf("radio error %d\n", err);
    }
    return err == TERN_OK;
}

static void bench_counts(void) {
    struct board_radio_counts counts;
    const struct board_radio_counts *c = &counts;
    board_radio_counts(&counts);
    int32_t rssi = bench_ours ? bench_rssi / (int32_t)bench_ours : 0;
    int32_t snr = bench_ours ? bench_snr_cdb / (int32_t)bench_ours : 0;
    printf("counts: sync 0x%02X, %d dBm, sent %lu, preambles %lu, headers %lu, header errors %lu, "
           "crc errors %lu, frames %lu, test frames %lu, others %lu, mean %ld dBm, SNR %ld cB\n",
           cfg.sync_word, cfg.tx_power_dbm, (unsigned long)beacon_sent, (unsigned long)c->preambles,
           (unsigned long)c->headers, (unsigned long)c->header_errors, (unsigned long)c->crc_errors,
           (unsigned long)c->frames, (unsigned long)bench_ours, (unsigned long)bench_others,
           (long)rssi, (long)snr);
}

static void poll_beacon(void) {
    uint8_t frame[BEACON_LEN];
    if (!beacon_running || transmitting) {
        return;
    }
    if (beacon_left == 0) {
        beacon_running = false;
        printf("beacon: done, %lu sent\n", (unsigned long)beacon_sent);
        return;
    }
    if (board_now() < beacon_next) {
        return;
    }
    memcpy(frame, beacon_text, sizeof beacon_text);
    frame[BEACON_LEN - 4] = (uint8_t)(beacon_number >> 24);
    frame[BEACON_LEN - 3] = (uint8_t)(beacon_number >> 16);
    frame[BEACON_LEN - 2] = (uint8_t)(beacon_number >> 8);
    frame[BEACON_LEN - 1] = (uint8_t)beacon_number;
    if (transmit(frame, sizeof frame) != 0) {
        beacon_next = board_now() + beacon_gap;
        beacon_left--;
        beacon_sent++;
        beacon_number++;
    } else {
        /* Refused, and said why: it is still owed, and tried again no sooner than a second on.
         * 'bench off' ends a run that cannot finish. */
        beacon_next = board_now() + (beacon_gap > 1000000000LL ? beacon_gap : 1000000000LL);
    }
}

/* What the router signs its announces with, and checks its neighbours' with: the node's routing
 * key, blinded from its identity key, Ed25519 all the same, as the specification's "Signed" and
 * "Routing ids" require. */
static void route_sign(void *ctx, const uint8_t *m, size_t len, uint8_t sig[TERN_ANNOUNCE_SIG]) {
    tern_identity_sign_blinded(ctx, TERN_EPOCH, m, len, sig);
}

/* The neighbours' routing keys are checked as each is first heard, and not again while the cache
 * holds it: the check is half of what an announce costs to verify. */
static struct tern_address_cache neighbour_addresses;

static bool route_verify(void *ctx, const uint8_t key[TERN_ADDRESS_LEN], const uint8_t *m,
                         size_t len, const uint8_t sig[TERN_ANNOUNCE_SIG]) {
    (void)ctx;
    return tern_address_verify_cached(&neighbour_addresses, key, m, len, sig);
}

/* The band a region's radios keep to, for a frequency set by hand, at the profile's power: New
 * Zealand allows it only above 920 MHz, and each of the others has the band its rule names
 * (draft/phy.md). */
static void bench_band(uint32_t *lo, uint32_t *hi) {
    if (region == tern_region(TERN_REGION_EU868)) {
        *lo = 863000000;
        *hi = 870000000;
    } else if (region == tern_region(TERN_REGION_AU915) ||
               region == tern_region(TERN_REGION_CL915)) {
        *lo = 915000000;
        *hi = 928000000;
    } else if (region == tern_region(TERN_REGION_NZ915)) {
        *lo = 920000000;
        *hi = 928000000;
    } else if (region == tern_region(TERN_REGION_MY919)) {
        *lo = 919000000;
        *hi = 923000000;
    } else if (region == tern_region(TERN_REGION_TH920)) {
        *lo = 920000000;
        *hi = 925000000;
    } else if (region == tern_region(TERN_REGION_RU868)) {
        *lo = 868700000;
        *hi = 869200000;
    } else if (region == tern_region(TERN_REGION_KZ863)) {
        *lo = 863000000;
        *hi = 868000000;
    } else {
        *lo = 902000000;
        *hi = 928000000;
    }
}

/* The commands that move the board to another channel or modulation. */
static bool bench_channel(const char *line) {
    unsigned long v;
    struct tern_radio_config was = cfg;
    uint32_t lo, hi;
    bench_band(&lo, &hi);
    if (sscanf(line, "freq %lu", &v) == 1) {
        /* The whole channel inside the band, not only its centre. */
        if (v < lo + cfg.mod.bw_hz / 2 || v > hi - cfg.mod.bw_hz / 2) {
            printf("not in %s's band, %lu to %lu Hz, with %lu Hz of bandwidth\n", region->name,
                   (unsigned long)lo, (unsigned long)hi, (unsigned long)cfg.mod.bw_hz);
            return true;
        }
        cfg.freq_hz = (uint32_t)v;
    } else if (sscanf(line, "sf %lu", &v) == 1) {
        if (v < 7 || v > 12) {
            printf("a spreading factor is 7 to 12\n");
            return true;
        }
        cfg.mod.sf = (uint8_t)v;
    } else if (sscanf(line, "bw %lu", &v) == 1) {
        if ((v != 62500 && v != 125000 && v != 250000 && v != 500000) || cfg.freq_hz < lo + v / 2 ||
            cfg.freq_hz > hi - v / 2) {
            printf("a bandwidth is 62500, 125000, 250000 or 500000 Hz, and inside the band\n");
            return true;
        }
        cfg.mod.bw_hz = (uint32_t)v;
    } else {
        return false;
    }
    if (!bench) {
        printf("that is for the bench: 'bench on' first\n");
        cfg = was;
    } else if (transmitting || beacon_running) {
        printf("busy: frames are still being sent\n");
        cfg = was;
    } else {
        off_profile = true;
        if (bench_configure()) {
            printf("radio: %lu Hz, SF%u, %lu Hz\n", (unsigned long)cfg.freq_hz, cfg.mod.sf,
                   (unsigned long)cfg.mod.bw_hz);
        }
    }
    return true;
}

/* The bench's commands. False if the line is not one of them. */
static bool bench_command(char *line) {
    unsigned long a, b;
    long dbm;
    if (strcmp(line, "bench on") == 0 || strcmp(line, "bench off") == 0) {
        bench = line[7] == 'n';
        beacon_running = false;
        printf("bench %s\n", bench ? "on: no routing or first contact until 'bench off'" : "off");
        return true;
    }
    if (strcmp(line, "counts") == 0) {
        bench_counts();
        return true;
    }
    if (strcmp(line, "counts reset") == 0) {
        board_radio_counts_reset();
        beacon_sent = bench_ours = bench_others = 0;
        bench_rssi = bench_snr_cdb = 0;
        printf("counts reset\n");
        return true;
    }
    if (bench_channel(line)) {
        return true;
    }
    bool is_sync = sscanf(line, "sync %lx", &a) == 1;
    bool is_power = !is_sync && sscanf(line, "power %ld", &dbm) == 1;
    bool is_beacon = !is_sync && !is_power && sscanf(line, "beacon %lu %lu", &a, &b) == 2;
    if (!is_sync && !is_power && !is_beacon) {
        return false;
    }
    if (!bench) {
        printf("that is for the bench: 'bench on' first\n");
    } else if (transmitting || beacon_running) {
        printf("busy: frames are still being sent\n");
    } else if (is_sync) {
        if (a > 0xFF) {
            printf("a sync word is one byte\n");
            return true;
        }
        cfg.sync_word = (uint8_t)a;
        off_profile = off_profile || cfg.sync_word != TERN_SYNC_WORD;
        if (bench_configure()) {
            printf("sync word 0x%02X, which an SX126x takes as 0x%04X\n", cfg.sync_word,
                   tern_sync_word_sx126x(cfg.sync_word));
        }
    } else if (is_power) {
        struct tern_radio_config allowed;
        if (!board_power_ok((int)dbm) ||
            tern_region_radio(region, (int8_t)dbm, CONFIG_TERN_ANTENNA_DBI, &allowed) != TERN_OK) {
            printf("%ld dBm is not a power this radio gives and %s allows\n", dbm, region->name);
            return true;
        }
        cfg.tx_power_dbm = (int8_t)dbm;
        if (bench_configure()) {
            printf("power %d dBm\n", cfg.tx_power_dbm);
        }
    } else {
        beacon_left = (uint32_t)a;
        beacon_gap = (tern_time)b * 1000000;
        beacon_next = board_now();
        beacon_running = true;
        printf("beacon: %lu frames of %d bytes, %lu ms apart\n", a, BEACON_LEN, b);
    }
    return true;
}

/* --- The companion link ----------------------------------------------------------------------- */

/* One frame to a client: as a notification over Bluetooth, or on the USB port, wrapped, after
 * whatever the console has printed. */
/* The answer to what the board last asked of the link itself (ask()): its type, an ERROR's code
 * and a QUEUED's id, all ask() reads. Not a whole message: a classic ESP32 has no RAM for one. */
static struct {
    uint8_t type, code;
    uint32_t id;
} board_answer;

static void link_out(void *ctx, unsigned conn, const uint8_t *frame, size_t len) {
    uint8_t wrapped[TERN_COMPANION_STREAM_MAX];
    (void)ctx;
    if (conn == LINK_BOARD) {
        /* The board's own connection: its answers are kept for ask(), and it has no use for
         * news of what it can see for itself. */
        if (len >= 2 && frame[0] >= TERN_C_OK && frame[0] < TERN_C_SELF) {
            board_answer.type = frame[0];
            board_answer.code = frame[0] == TERN_C_ERROR && len >= 3 ? frame[2] : 0;
            board_answer.id = frame[0] == TERN_C_QUEUED && len >= 6
                                  ? (uint32_t)frame[2] << 24 | (uint32_t)frame[3] << 16 |
                                        (uint32_t)frame[4] << 8 | frame[5]
                                  : 0;
        }
        return;
    }
    if (conn == LINK_BLE) {
        ble_send(frame, len);
        return;
    }
#if TERN_LINK_APP
    if (conn == LINK_APP) {
        app_link_out(frame, len);
        return;
    }
#endif
    size_t n = tern_companion_wrap(frame, len, wrapped);
    fflush(stdout);
    if (n != 0) {
        board_console_write(wrapped, n);
    }
}

/* How long until the longest frame could go, by the region's limit: worked out on a copy of the
 * account, a slice at a time. */
static uint32_t duty_wait_ms(tern_time now) {
    static struct tern_duty ahead;
    tern_time air = tern_lora_airtime(&cfg.mod, 255);
    if (tern_duty_allows(&duty, now, air)) {
        return 0;
    }
    ahead = duty;
    for (int k = 1; k <= TERN_DUTY_SLICES; k++) {
        if (tern_duty_allows(&ahead, now + k * duty.slice, air)) {
            return (uint32_t)(k * duty.slice / 1000000);
        }
    }
    return (uint32_t)(TERN_DUTY_SLICES * duty.slice / 1000000);
}

/* The SNR, in quarter-dB, a neighbour's last announce was heard at, or 0 if it is not known. */
/* --- The satellite receiver ------------------------------------------------------------------ */

#define RECEIVER_BYTES 256      /* read in one turn of the loop, at most: a second of sentences */
#define RECEIVER_LOST TERN_S(5) /* a receiver that has given no fix this long has none */

/* The board's receiver (board.h), as FIX tells a client of it: none, off, searching or fixed. */
static uint8_t receiver = TERN_C_RECEIVER_NONE;
static struct tern_nmea nmea;
static tern_time receiver_fixed_at;
static struct tern_nmea_fix receiver_last; /* the last fix it gave, for 'status' */
static uint32_t receiver_said;  /* its sentences that told of a fix or of none, since it was on */
static uint32_t receiver_bytes; /* and the bytes that came from it */
static tern_time receiver_speed_at;  /* when its UART was last set to a speed */
#define RECEIVER_SPEED_TRY TERN_S(5) /* a speed at which nothing made sense this long is not it */

/* Turns the receiver on or off, as the setting says: a fix it gave stays the node's until a newer
 * comes (draft/companion.md, SET 7). */
static void receiver_power(bool on) {
    if (!board_gnss()) {
        receiver = TERN_C_RECEIVER_NONE;
        return;
    }
    bool running = receiver == TERN_C_RECEIVER_SEARCHING || receiver == TERN_C_RECEIVER_FIXED;
    if (receiver != TERN_C_RECEIVER_NONE && running == on) {
        return;
    }
    if (!board_gnss_power(on) && on) {
        printf("the satellite receiver did not start\n");
        (void)board_gnss_power(false);
        on = false;
    }
    tern_nmea_init(&nmea);
    receiver_said = 0;
    receiver_bytes = 0;
    receiver_speed_at = board_now();
    receiver = on ? TERN_C_RECEIVER_SEARCHING : TERN_C_RECEIVER_OFF;
}

/* What the receiver has said since the last turn: each fix goes to the link, which tells clients
 * and shares it as the user chose. A receiver that says it has none, or falls silent, is
 * searching again. */
static void poll_receiver(void) {
    if (receiver != TERN_C_RECEIVER_SEARCHING && receiver != TERN_C_RECEIVER_FIXED) {
        return;
    }
    tern_time now = board_now();
    uint8_t c;
    struct tern_nmea_fix fix;
    for (int n = 0; n < RECEIVER_BYTES && board_gnss_read(&c); n++) {
        receiver_bytes++;
        switch (tern_nmea_push(&nmea, c, &fix)) {
        case TERN_NMEA_FIX:
            receiver_said++;
            receiver = TERN_C_RECEIVER_FIXED;
            receiver_fixed_at = now;
            receiver_last = fix;
            link_receiver_fix(&companion, now, fix.lat, fix.lon,
                              fix.altitude == TERN_NMEA_NO_ALTITUDE ? TERN_C_NO_ALTITUDE
                                                                    : fix.altitude,
                              fix.accuracy, fix.satellites);
            break;
        case TERN_NMEA_NO_FIX:
            receiver_said++;
            receiver = TERN_C_RECEIVER_SEARCHING;
            break;
        case TERN_NMEA_NOTHING:
            break;
        }
    }
    /* Until it is heard, a receiver that may talk at either of two speeds is tried at each. */
    if (receiver_said == 0 && now - receiver_speed_at > RECEIVER_SPEED_TRY) {
        receiver_speed_at = now;
        if (board_gnss_other_speed()) {
            tern_nmea_init(&nmea);
            receiver_bytes = 0;
        }
    }
    if (receiver == TERN_C_RECEIVER_FIXED && now - receiver_fixed_at > RECEIVER_LOST) {
        receiver = TERN_C_RECEIVER_SEARCHING;
    }
}

/* Degrees, from 10^-7 degree, to the seventh place. */
static void print_degrees(int32_t e7) {
    printf("%s%ld.%07ld", e7 < 0 ? "-" : "", labs((long)(e7 / 10000000)),
           labs((long)(e7 % 10000000)));
}

static void receiver_status(void) {
    static const char *const said[] = {"none", "off", "searching for a fix", "fixed"};
    if (receiver == TERN_C_RECEIVER_NONE) {
        return;
    }
    printf("satellite receiver: %s", said[receiver]);
    if (receiver == TERN_C_RECEIVER_SEARCHING) {
        /* A receiver that has said nothing is not there, or not on the pins it is taken to be. */
        if (receiver_said == 0 && receiver_bytes == 0) {
            printf(", and it has said nothing since it was turned on");
        } else if (receiver_said == 0) {
            /* Bytes, but no sentence: a receiver at another speed. */
            printf(", and nothing it has sent since it was turned on (%lu bytes) made sense",
                   (unsigned long)receiver_bytes);
        } else {
            printf(", heard from %lu times", (unsigned long)receiver_said);
        }
    }
    if (receiver_fixed_at != 0) {
        const struct tern_nmea_fix *f = &receiver_last;
        printf("; last fix %lld s ago at ",
               (long long)((board_now() - receiver_fixed_at) / 1000000000LL));
        print_degrees(f->lat);
        printf(", ");
        print_degrees(f->lon);
        printf(", from %u satellites", (unsigned)f->satellites);
    }
    printf(". A client turns it on and off.\n");
}

static int8_t snr_of(uint32_t id) {
    int8_t snr = 0;
    for (size_t k = 0; k < NEIGHBOURS; k++) {
        snr = heard_snr[k].id == id ? heard_snr[k].snr : snr;
    }
    return snr;
}

static bool power_follows_region(void);
static char *make_ble_name(char *name);
static uint32_t ble_key(void);

static void link_view(void *ctx, struct link_view *v) {
    tern_time now = board_now();
    (void)ctx;
    memset(v, 0, sizeof *v);
    memcpy(v->address, demo.id.address, TERN_ADDRESS_LEN);
    v->role = route.config.relay ? 1 : 0;
    v->region = region->name;
    v->power = cfg.tx_power_dbm;
    v->most = power_follows_region() ? 1 : 0;
    v->locked = settings.locked ? 1 : 0;
    v->pairing = settings.passkey != PASSKEY_RANDOM ? TERN_C_PAIRING_SET
                 : have_screen                      ? TERN_C_PAIRING_SHOWN
                                                    : TERN_C_PAIRING_DEFAULT;
    v->time = clock_now();
    v->cards = settings.cards;
    v->card_name_len = settings.card_name_len;
    memcpy(v->card_name, settings.card_name, settings.card_name_len);
    for (int i = 0; i < NEIGHBOURS && v->n_neighbours < LINK_NEIGHBOURS; i++) {
        const struct tern_route_neighbour *n = &neighbours[i];
        if (!n->used) {
            continue;
        }
        int8_t snr = snr_of(n->id);
        tern_time ago = (now - n->heard) / 1000000000LL;
        v->neighbours[v->n_neighbours++] = (struct link_neighbour){
            .id = n->id,
            .role = n->relay ? 1 : 0,
            .snr = snr,
            .heard = (uint16_t)(ago > 0xFFFF ? 0xFFFF : ago),
        };
    }
    if (region->duty_ppm < TERN_DUTY_UNLIMITED) {
        v->period_s = region->duty_window_s;
        v->allowed_ms = (uint32_t)(duty.limit / 1000000);
        v->used_ms = (uint32_t)(tern_duty_used(&duty, now) / 1000000);
        v->wait_ms = duty_wait_ms(now);
    }
    v->millivolts = battery_mv;
    bool external = board_external_power();
    /* 255, unknown, with no battery, or at a charger's voltage (power.h) */
    v->percent = power_percent_on(battery_mv, external);
    /* draft/companion.md, POWER: bit 0 charging, bit 1 on external power. */
    v->power_flags = (uint8_t)((watch.charging ? 0x01 : 0) | (external ? 0x02 : 0));
    v->receiver = receiver;
    /* Sleeping (draft/companion.md, SLEEP), as 'sleep' tells it at the console. */
    v->wake = (uint16_t)tern_sleep_wake_s(route.config.sleep_wake);
    v->listen = route.config.sleep_listen_s < TERN_SLEEP_LISTEN_MIN_S ? TERN_SLEEP_LISTEN_MIN_S
                                                                      : route.config.sleep_listen_s;
    uint32_t keeper = 0;
    tern_time until = 0;
    if (route.config.relay || route.config.sleep_wake == 0) {
        v->sleep_state = TERN_C_SLEEP_AWAKE;
    } else if (tern_route_sleeping(&route, &keeper)) {
        v->sleep_state = TERN_C_SLEEP_ASLEEP;
        v->keeper = keeper;
    } else if (!route.starting && tern_route_resting(&route, now, &keeper, &until)) {
        tern_time s = until > now ? (until - now) / 1000000000LL : 0;
        v->sleep_state = TERN_C_SLEEP_RESTING;
        v->keeper = keeper;
        v->retry = (uint16_t)(s > 0xFFFF ? 0xFFFF : s);
    } else {
        v->sleep_state = TERN_C_SLEEP_WAITING;
    }
}

static const struct tern_region *region_named(const uint8_t *name, size_t len) {
    for (int id = TERN_REGION_US915; id < TERN_REGION_END; id++) {
        const struct tern_region *r = tern_region((enum tern_region_id)id);
        if (r != NULL && strlen(r->name) == len && memcmp(r->name, name, len) == 0) {
            return r;
        }
    }
    return NULL;
}

/* A setting from a client. Region, role and power take a restart, since the radio and the router
 * were set up with them; the passkey is for the next Bluetooth pairing. */
/* The power the build sends at in region r, into the antenna: the most the board gives that the
 * region allows (TERN_TX_POWER_MOST), as far as it can reach, or the power the build sets. Power
 * control sends each frame lower where its neighbour needs less. */
/* The most this board may send at in region r, into the antenna: the most it gives that the region
 * allows, as far as it can reach. */
static int8_t most_power(const struct tern_region *r) {
    return tern_region_nearest_dbm(r, board_power_max(), TX_MIN_DBM, CONFIG_TERN_ANTENNA_DBI);
}

/* Whether the board's power follows its region, as the most it may send at there, rather than being
 * a number: once a client asks for the most, and with TERN_TX_POWER_MOST until a client sets a
 * power. */
static bool power_follows_region(void) {
#ifdef CONFIG_TERN_TX_POWER_MOST
    return settings.power == POWER_UNSET || settings.power == POWER_MOST;
#else
    return settings.power == POWER_MOST;
#endif
}

static int8_t build_power(const struct tern_region *r) {
#ifdef CONFIG_TERN_TX_POWER_MOST
    return most_power(r);
#else
    (void)r;
    return CONFIG_TERN_TX_POWER_DBM;
#endif
}

/* What the settings say to send at in region r, before it is checked against the region. */
static int8_t settings_power(const struct tern_region *r) {
    if (power_follows_region()) {
        return most_power(r);
    }
    return settings.power != POWER_UNSET ? settings.power : build_power(r);
}

static uint8_t set_setting(const struct tern_companion_msg *m);
static uint8_t link_set(void *ctx, const struct tern_companion_msg *m) {
    uint8_t code = set_setting(m);
    /* Over the mesh, on trial: the settings it replaced come back unless an owner is heard from
     * again (draft/managing.md, "Trial"). A setting that changed nothing is on trial too. */
    if (code == 0 && managing) {
        trial.on = 1;
        if (!store_save(ctx, "trial", &trial, sizeof trial)) {
            printf("the setting is on trial, but a restart would keep it: flash took no record\n");
        }
        trial_end = board_now() + TERN_MANAGE_TRIAL;
        printf("set by an owner over the mesh: on trial for %u s\n",
               (unsigned)(TERN_MANAGE_TRIAL / TERN_S(1)));
    }
    return code;
}

static uint8_t set_setting(const struct tern_companion_msg *m) {
    struct settings next = settings;
    struct tern_radio_config check;
    bool restart = true;
    switch (m->setting) {
    case TERN_C_SET_REGION: {
        const struct tern_region *r = region_named(m->text, m->text_len);
        if (r == NULL) {
            return TERN_C_ERR_REFUSED;
        }
        /* A power that follows the region is the most the new one allows, worked out again at
         * start, and is not saved: a number saved here would stay behind when the region changed
         * again. A power a client set moves into the region's limits, if it is outside them: up
         * to TH920's floor, down to KZ863's ceiling. Only the node knows its antenna, and one
         * region's limits need not overlap another's, so no client could set the power first. */
        bool follows = power_follows_region();
        int8_t power = follows ? most_power(r)
                               : tern_region_nearest_dbm(r, cfg.tx_power_dbm, TX_MIN_DBM,
                                                         CONFIG_TERN_ANTENNA_DBI);
        if (!board_power_ok(power) ||
            tern_region_radio(r, power, CONFIG_TERN_ANTENNA_DBI, &check) != TERN_OK) {
            return TERN_C_ERR_REFUSED;
        }
        if (r == region) {
            return 0;
        }
        for (int id = TERN_REGION_US915; id < TERN_REGION_END; id++) {
            next.region = tern_region((enum tern_region_id)id) == r ? (uint8_t)id : next.region;
        }
        if (!follows && power != cfg.tx_power_dbm) {
            next.power = power;
        }
        break;
    }
    case TERN_C_SET_ROLE:
        if (m->role > 1) {
            return TERN_C_ERR_REFUSED;
        }
        if (m->role == (route.config.relay ? 1 : 0)) {
            return 0;
        }
        next.role = m->role;
        break;
    case TERN_C_SET_POWER:
        if (m->power == TERN_C_POWER_MOST) {
            /* The most, which the board works out for each region it is set to: a client's
             * version that has no most was answered with an error already (link.c). */
            int8_t most = most_power(region);
            if (!board_power_ok(most) ||
                tern_region_radio(region, most, CONFIG_TERN_ANTENNA_DBI, &check) != TERN_OK) {
                return TERN_C_ERR_REFUSED;
            }
            if (power_follows_region()) {
                return 0;
            }
#ifdef CONFIG_TERN_TX_POWER_MOST
            next.power = POWER_UNSET;
#else
            next.power = POWER_MOST;
#endif
            restart = most != cfg.tx_power_dbm;
            break;
        }
        if (!board_power_ok(m->power) ||
            tern_region_radio(region, m->power, CONFIG_TERN_ANTENNA_DBI, &check) != TERN_OK) {
            return TERN_C_ERR_REFUSED;
        }
        /* The power a client sets is kept, even where it is what the board sends at already: a
         * power that follows the region would not stay at it. */
        if (m->power == cfg.tx_power_dbm) {
            if (!power_follows_region()) {
                return 0;
            }
            restart = false; /* the radio sends at it already */
        }
        next.power = m->power;
        break;
    case TERN_C_SET_PASSKEY:
        if (m->passkey > 999999 && m->passkey != PASSKEY_RANDOM) {
            return TERN_C_ERR_REFUSED;
        }
        next.passkey = m->passkey;
        restart = false;
        break;
    case TERN_C_SET_CARDS:
        if (m->cards > 1) {
            return TERN_C_ERR_REFUSED;
        }
        next.cards = m->cards;
        restart = false;
        break;
    case TERN_C_SET_CARD_NAME: /* UTF-8 and short enough: the link read it so */
        memcpy(next.card_name, m->text, m->text_len);
        next.card_name_len = m->text_len;
        restart = false;
        break;
    case TERN_C_SET_WAKE:
    case TERN_C_SET_LISTEN: {
        /* Sleeping, kept as the console's 'sleep' keeps it: a relay keeps it too, and sleeps by
         * it only as a leaf. */
        uint16_t wake = route.config.sleep_wake;
        uint8_t listen = route.config.sleep_listen_s < TERN_SLEEP_LISTEN_MIN_S
                             ? TERN_SLEEP_LISTEN_MIN_S
                             : route.config.sleep_listen_s;
        if (m->setting == TERN_C_SET_WAKE) {
            if (m->wake != 0 && !tern_sleep_wake_ok(m->wake)) {
                return TERN_C_ERR_REFUSED;
            }
            wake = m->wake; /* seconds, which a promise's encoding is up to 32767 */
        } else {
            if (m->listen < TERN_SLEEP_LISTEN_MIN_S) {
                return TERN_C_ERR_REFUSED;
            }
            listen = m->listen;
        }
        next.sleep = doze_setting(wake, listen);
        restart = false;
        break;
    }
    case TERN_C_SET_LOCK:
        if (m->locked > 1) {
            return TERN_C_ERR_REFUSED;
        }
        next.locked = m->locked;
        restart = false;
        break;
    case TERN_C_SET_RECEIVER:
        /* A board without one may turn it off, and has nothing to turn on. */
        if (m->receiver > 1 || (m->receiver == 1 && !board_gnss())) {
            return TERN_C_ERR_REFUSED;
        }
        next.receiver_off = m->receiver ? 0 : 1;
        restart = false;
        break;
    default:
        return TERN_C_ERR_UNKNOWN;
    }
    if (!store_save(NULL, "settings", &next, sizeof next)) {
        return TERN_C_ERR_NOT_NOW;
    }
    bool renamed = next.card_name_len != settings.card_name_len ||
                   memcmp(next.card_name, settings.card_name, next.card_name_len) != 0;
    bool off = settings.cards && !next.cards;
    bool advertised = renamed || settings.cards != next.cards;
    settings = next;
    if (restart) {
        restart_due = restart_due == RESTART_NOW ? RESTART_NOW : RESTART_QUIET;
    }
    ble_passkey(ble_key());
    if (advertised && have_ble) {
        char name[BLE_NAME_MAX + 1];
        ble_rename(make_ble_name(name));
    }
    if (renamed || off) {
        card_changed();
    }
    if (m->setting == TERN_C_SET_RECEIVER) {
        receiver_power(!settings.receiver_off);
    }
    if (m->setting == TERN_C_SET_WAKE || m->setting == TERN_C_SET_LISTEN) {
        uint16_t wake;
        uint8_t listen;
        doze_setting_read(settings.sleep, &wake, &listen);
        tern_route_sleep_set(&route, wake, listen);
        sleep_tell_retry = 0;
        sleep_sessions_at = 0;
    }
    return 0;
}

static void link_set_time(void *ctx, uint32_t time) {
    (void)ctx;
    clock_base = time;
    clock_at = board_now();
}

static bool link_session(void *ctx, const uint8_t address[TERN_ADDRESS_LEN]) {
    (void)ctx;
    return demo_peer(&demo, address) >= 0;
}

/* CONTACT's wake: what the session's other end last said of its sleeping, in seconds. */
static uint16_t link_wake(void *ctx, const uint8_t address[TERN_ADDRESS_LEN]) {
    (void)ctx;
    int slot = demo_peer(&demo, address);
    return slot < 0 ? 0 : (uint16_t)tern_sleep_wake_s(peer_wake[slot]);
}

static uint8_t link_end_session(void *ctx, const uint8_t address[TERN_ADDRESS_LEN]) {
    (void)ctx;
    int slot = demo_peer(&demo, address);
    if (slot < 0) {
        return 0;
    }
    if (!demo_forget(&demo, slot)) {
        return TERN_C_ERR_NOT_NOW; /* the flash would not forget it, so it is kept */
    }
    /* The link says what became of them, after it has answered. */
    pending_drop(slot, false);
    return 0;
}

static bool link_trusted(void *ctx, const uint8_t address[TERN_ADDRESS_LEN]) {
    (void)ctx;
    return link_contact(&companion, address);
}

/* CONTACT's says: the name a contact gave in the first contact that made the session with it. */
static size_t link_says(void *ctx, const uint8_t address[TERN_ADDRESS_LEN], uint8_t *name) {
    (void)ctx;
    return demo_says(&demo, address, name);
}

static uint8_t link_why(void *ctx, const uint8_t address[TERN_ADDRESS_LEN]) {
    uint16_t wait;
    int slot = demo_peer(&demo, address);
    return slot >= 0 ? pending_reason(slot, 0, &wait) : TERN_C_WAIT_SESSION;
}

static size_t link_load(void *ctx, void *buf, size_t cap) {
    (void)ctx;
    return plat_store_read("contacts", buf, cap);
}

static bool link_save(void *ctx, const void *buf, size_t len) {
    return store_save(ctx, "contacts", buf, len);
}

/* A board that had an identity before it kept its message ids ran a build that counted them from
 * 1 at every start. Clients may hold ids of that address, so it goes on from past any such a
 * build is likely to have given, and not from 1 again. */
static size_t link_load_groups(void *ctx, void *buf, size_t cap) {
    (void)ctx;
    return plat_store_read("groups", buf, cap);
}

static bool link_save_groups(void *ctx, const void *buf, size_t len) {
    return store_save(ctx, "groups", buf, len);
}

static bool link_load_ids(void *ctx, uint32_t *next) {
    if (store_load(ctx, "ids", next, sizeof *next)) {
        return true;
    }
    if (had_identity) {
        *next = IDS_EARLIER;
        return true;
    }
    return false;
}

static bool link_save_ids(void *ctx, uint32_t next) {
    return store_save(ctx, "ids", &next, sizeof next);
}

static bool link_load_count(void *ctx, uint32_t *next) {
    return store_load(ctx, "gcount", next, sizeof *next);
}

static bool link_save_count(void *ctx, uint32_t next) {
    return store_save(ctx, "gcount", &next, sizeof next);
}

static size_t link_load_writers(void *ctx, uint8_t *buf, size_t cap) {
    (void)ctx;
    return plat_store_read("writers", buf, cap);
}

/* The groups' writers are saved like a message: only where the store has room to spare for what
 * the board must always be able to save (plat_store_save_if_room()). One that has not keeps what it
 * last saved, and after a restart knows its writers as they were then. */
static bool link_save_writers(void *ctx, const uint8_t *buf, size_t len) {
    (void)ctx;
    return plat_store_save_if_room("writers", buf, len);
}

/* What the user has forgotten: what the board must always be able to save, as contacts are. */
static size_t link_load_forgotten(void *ctx, uint8_t *buf, size_t cap) {
    (void)ctx;
    return plat_store_read("forgot", buf, cap);
}

static bool link_save_forgotten(void *ctx, const uint8_t *buf, size_t len) {
    return store_save(ctx, "forgot", buf, len);
}

/* The groups' writers are written as each group frame is accepted (heard_flood()); what flash did
 * not take then, the frame dropped, is tried again this often and no more, for the flash's sake. */
#define WRITERS_EVERY_S 60
static tern_time writers_tried; /* when they were last tried, or 0 if not since the start */

static void poll_writers(void) {
    tern_time now = board_now();
    if (writers_tried != 0 && now - writers_tried < (tern_time)WRITERS_EVERY_S * 1000000000LL) {
        return;
    }
    if (!link_keep_writers(&companion)) {
        writers_tried = now != 0 ? now : 1;
    }
}

/* The cards held, each under its own key, only with room to spare (link.h, "load_card"). */
static void card_key(char out[8], size_t place) { snprintf(out, 8, "h%03u", (unsigned)place); }

static size_t link_load_card(void *ctx, size_t place, uint8_t *buf, size_t cap) {
    (void)ctx;
    char key[8];
    card_key(key, place);
    return plat_store_read(key, buf, cap);
}

static bool link_save_card(void *ctx, size_t place, const uint8_t *buf, size_t len) {
    (void)ctx;
    char key[8];
    card_key(key, place);
    return plat_store_save_if_room(key, buf, len);
}

static size_t link_load_message(void *ctx, size_t place, uint8_t *buf, size_t cap) {
    (void)ctx;
    return plat_message_load(place, buf, cap);
}

static enum link_saved link_save_message(void *ctx, size_t place, const uint8_t *buf, size_t len) {
    (void)ctx;
    return plat_message_save(place, buf, len);
}

static bool link_load_state(void *ctx, size_t place, uint64_t *state) {
    (void)ctx;
    return plat_state_load(place, state);
}

static bool link_save_state(void *ctx, size_t place, uint64_t state) {
    (void)ctx;
    return plat_state_save(place, state);
}

/* --- The console ------------------------------------------------------------------------------ */

/* The sessions this board holds, by the numbers 'to' and 'drop' take. */
/* Asks the link for something as a client would, and says so if it is refused. True if it was
 * done: the answer is then in board_answer. */
static bool ask(struct tern_companion_msg *q) {
    uint8_t frame[TERN_COMPANION_MAX_FRAME];
    q->seq = 1;
    size_t len = tern_companion_write(q, frame);
    board_answer.type = TERN_C_ERROR;
    board_answer.code = TERN_C_ERR_MALFORMED;
    board_answer.id = 0;
    if (len != 0) {
        link_receive(&companion, LINK_BOARD, board_now(), frame, len);
    }
    if (board_answer.type != TERN_C_ERROR) {
        return true;
    }
    switch (board_answer.code) {
    case TERN_C_ERR_FULL:
        printf("no room: this board holds %d groups and %d messages at most\n", LINK_GROUPS,
               LINK_MESSAGES);
        break;
    case TERN_C_ERR_NOT_HELD:
        printf("no such group, or no such invite: 'groups' lists both\n");
        break;
    case TERN_C_ERR_REFUSED:
        printf("nothing to send\n");
        break;
    case TERN_C_ERR_NOT_NOW:
        printf("not now: the flash would not take it\n");
        break;
    default:
        printf("not done: too long, or not text\n");
        break;
    }
    return false;
}

static void groups_list(void) {
    int n = 0;
    for (int i = 0; i < LINK_GROUPS; i++) {
        const struct link_group *g = &companion.groups[i];
        if (g->used) {
            printf("  %d  \"%.*s\"  id ", i + 1, (int)g->name_len, (const char *)g->name);
            for (size_t k = 0; k < sizeof g->id; k++) {
                printf("%02x", g->id[k]);
            }
            printf("\n");
            n++;
        }
    }
    if (n == 0) {
        printf("no groups: 'group new <name>' makes one, and 'group join <id>' takes an "
               "invite\n");
    }
    for (size_t i = 0; i < LINK_MESSAGES; i++) {
        const struct link_message *x = &companion.messages[i];
        if (x->used && x->kind == LINK_KIND_INVITE && x->state == TERN_C_RECEIVED) {
            printf("  invite %lu to \"%.*s\" from ", (unsigned long)x->id, (int)x->text_len,
                   (const char *)x->text);
            print_address(x->address);
            printf("\n");
        }
    }
}

/* The group a number typed at the console names, as 'groups' lists them; false, and said, if
 * there is none. */
static bool group_numbered(const char *text, struct tern_companion_msg *q, const char **rest) {
    char *end;
    long n = strtol(text, &end, 10);
    if (end == text || n < 1 || n > LINK_GROUPS || !companion.groups[n - 1].used) {
        printf("no such group: 'groups' lists them by number\n");
        return false;
    }
    memcpy(q->group, companion.groups[n - 1].id, sizeof q->group);
    while (*end == ' ') {
        end++;
    }
    *rest = end;
    return true;
}

/* 'group ...': everything a client can do with groups, from the console. */
static void group_command(const char *line) {
    struct tern_companion_msg q = {0};
    const char *rest = "";
    if (strncmp(line, "new ", 4) == 0) {
        size_t len = strlen(line + 4);
        if (len > TERN_COMPANION_NAME_MAX) {
            printf("too long: a group's name is at most %d bytes\n", TERN_COMPANION_NAME_MAX);
            return;
        }
        q.type = TERN_C_MAKE_GROUP;
        q.text_len = (uint8_t)len;
        memcpy(q.text, line + 4, len);
        if (ask(&q)) {
            printf("made the group \"%s\". 'group invite <number>' asks a peer in.\n", line + 4);
        }
    } else if (strncmp(line, "invite ", 7) == 0) {
        if (demo.last < 0) {
            printf("nobody to invite: %s\n", result_text(DEMO_UNPAIRED));
        } else if (group_numbered(line + 7, &q, &rest)) {
            q.type = TERN_C_SEND_INVITE;
            memcpy(q.address, demo.s[demo.last].peer, TERN_ADDRESS_LEN);
            if (ask(&q)) {
                printf("inviting ");
                print_address(q.address);
                printf("\n");
            }
        }
    } else if (strncmp(line, "join ", 5) == 0) {
        q.type = TERN_C_JOIN;
        q.id = (uint32_t)strtoul(line + 5, NULL, 10);
        if (ask(&q)) {
            printf("joined\n");
        }
    } else if (strncmp(line, "send ", 5) == 0) {
        if (group_numbered(line + 5, &q, &rest)) {
            size_t len = strlen(rest);
            if (len > TERN_COMPANION_TEXT_MAX) {
                printf("not sent: too long: at most %d bytes\n", TERN_COMPANION_TEXT_MAX);
                return;
            }
            q.type = TERN_C_SEND_GROUP;
            q.ref = plat_random32();
            q.text_len = (uint8_t)len;
            memcpy(q.text, rest, len);
            (void)ask(&q);
        }
    } else if (strncmp(line, "leave ", 6) == 0) {
        if (group_numbered(line + 6, &q, &rest)) {
            q.type = TERN_C_LEAVE_GROUP;
            if (ask(&q)) {
                printf("left\n");
            }
        }
    } else {
        printf("group new <name>, group invite <number>, group join <id>, group send <number> "
               "<text>, group leave <number>\n");
    }
}

static void peers(void) {
    if (demo_peers(&demo) == 0) {
        printf("sessions: none. %s\n", result_text(DEMO_UNPAIRED));
        return;
    }
    printf("sessions: %u of %d\n", (unsigned)demo_peers(&demo), DEMO_PEERS);
    for (int i = 0; i < DEMO_PEERS; i++) {
        const struct demo_state *s = &demo.s[i];
        if (s->role == 0) {
            continue;
        }
        printf("  %d%s as %s, %lu sent (next counter %lu), %lu heard, with ", i + 1,
               i == demo.last ? " ('send' goes here)" : "",
               s->role == TERN_INITIATOR ? "initiator" : "responder", (unsigned long)s->sent,
               (unsigned long)s->session.tx.next, (unsigned long)s->heard);
        print_address(s->peer);
        printf("\n");
    }
}

/* Where the loop was when the watchdog last restarted the board, if it has since power came on:
 * said at the start after it, and by 'status'. */
static void print_watchdog(const struct crumb *c) {
    printf("the watchdog restarted this board %u time%s since power came on; the last time, the "
           "loop had stopped in %s, on pass %lu\n",
           (unsigned)c->restarts, c->restarts == 1 ? "" : "s", crumb_name(c->last_step),
           (unsigned long)c->last_pass);
}

static void status(void) {
    char link[TERN_ADDRESS_LINK_LEN + 1], code[TERN_SHORT_CODE_LEN + 1];
    tern_address_link(demo.id.address, link);
    tern_link_tappable(link);
    tern_short_code(demo.id.address, code);
    printf("this board's address: ");
    print_address(demo.id.address);
    printf("\nas a link: %s\nits short code: %s\n", link, code);
    printf("radio: %s%s, %lu Hz, SF%u, %lu Hz, CR 4/%u, %d dBm, sync word 0x%02X\n", region->name,
           off_profile ? " (not the region's settings)" : "", (unsigned long)cfg.freq_hz,
           cfg.mod.sf, (unsigned long)cfg.mod.bw_hz, 4 + cfg.mod.cr, cfg.tx_power_dbm,
           cfg.sync_word);
    if (region->duty_ppm < TERN_DUTY_UNLIMITED) {
        printf("transmitted: %lld ms of the %lld ms allowed in any %lu s\n",
               (long long)(tern_duty_used(&duty, board_now()) / 1000000),
               (long long)(duty.limit / 1000000), (unsigned long)region->duty_window_s);
    }
    {
        struct tern_airtime_bucket own = budget.own, relayed = budget.relayed;
        (void)tern_airtime_bucket_holds(&own, board_now(), 0); /* brought up to date */
        (void)tern_airtime_bucket_holds(&relayed, board_now(), 0);
        printf("airtime budget: %lld ms of %lld ms left for its own frames",
               (long long)(own.have / 1000000000000LL), (long long)(own.most / 1000000000000LL));
        if (budget.relay) {
            printf(", %lld ms of %lld ms for frames it passes on",
                   (long long)(relayed.have / 1000000000000LL),
                   (long long)(relayed.most / 1000000000000LL));
        }
        printf("\n");
    }
    unsigned heard_n = 0, up_n = 0, routed = 0;
    for (int i = 0; i < NEIGHBOURS; i++) {
        heard_n += neighbours[i].used;
        up_n += neighbours[i].used && neighbours[i].up;
    }
    for (size_t i = 0; i < destinations_n; i++) {
        routed += destinations[i].used && destinations[i].sel != 0;
    }
    printf("routing: id %08lx, a %s, hears %u, %u of them both ways, routes to %u of the %u it has "
           "room for. 'routes' lists them.\n",
           (unsigned long)route.id, route.config.relay ? "relay" : "leaf", heard_n, up_n, routed,
           (unsigned)destinations_n);
    const struct tern_forward_counts *fc = &forward.counts;
    printf("forwarding: passed on %lu, sent %lu hops again and gave %lu up; dropped %lu with no "
           "route, %lu with no room; waited %lu times for a frame being received\n",
           (unsigned long)fc->passed_on, (unsigned long)fc->sent_again, (unsigned long)fc->given_up,
           (unsigned long)fc->no_route, (unsigned long)fc->no_room, (unsigned long)held_back);
    if (own_wake() != 0) {
        uint32_t keeper = 0, on = doze_on_permille(&doze, board_now());
        bool asleep = tern_route_sleeping(&route, &keeper);
        printf("sleep: on, every %lu s; %s; radio on %lu.%lu%% of the time. 'sleep' says more.\n",
               (unsigned long)tern_sleep_wake_s(own_wake()),
               asleep ? "asleep"
               : tern_route_resting(&route, board_now(), &keeper, &(tern_time){0})
                   ? "not asleep: no relay answers polls"
                   : "waiting for a keeper",
               (unsigned long)(on / 10), (unsigned long)(on % 10));
    }
    if (demo.h.phase == DEMO_INITIATING || demo.h.phase == DEMO_RESPONDING) {
        printf("first contact: under way, as the %s\n",
               demo.h.phase == DEMO_INITIATING ? "initiator" : "responder");
    }
    receiver_status();
    peers();
    if (board_now() < demo.accept_until) {
        printf("accepting contact from a new peer for another %lld s\n",
               (long long)((demo.accept_until - board_now()) / 1000000000LL));
    }
    unsigned kept = 0, held = 0;
    for (size_t i = 0; i < LINK_MESSAGES; i++) {
        kept += companion.messages[i].used && companion.messages[i].saved;
        held += companion.messages[i].used && !companion.messages[i].saved;
    }
    unsigned used, total, spare;
    if (plat_store_usage(&used, &total, &spare)) {
        printf("messages: %u saved, %u held only until a restart; storage: %u of %u entries used, "
               "%u to spare\n",
               kept, held, used, total, spare);
    }
    if (plat_crumb()->restarts != 0) {
        print_watchdog(plat_crumb());
    }
}

static void routes(void) {
    tern_time now = board_now();
    printf("routing id %08lx, seq %u, announcing every %lld s at most\n", (unsigned long)route.id,
           route.seq, (long long)(route.interval / 1000000000LL));
    printf("neighbours:\n");
    for (int i = 0; i < NEIGHBOURS; i++) {
        const struct tern_route_neighbour *n = &neighbours[i];
        if (!n->used) {
            continue;
        }
        printf("  %08lx  %s  %s  needs %ld dBm to reach", (unsigned long)n->id,
               n->relay ? "relay" : "leaf ", n->up ? "up  " : "down", (long)(n->floor / 16));
        if (n->theirs != 0) {
            printf(", hears us with %d dB to spare", n->theirs - 128);
        } else {
            printf(", has not said it hears us");
        }
        printf(", heard %lld s ago\n", (long long)((now - n->heard) / 1000000000LL));
    }
    printf("routes:\n");
    for (size_t i = 0; i < destinations_n; i++) {
        uint32_t next;
        uint16_t metric;
        if (destinations[i].used && tern_route_next(&route, destinations[i].id, &next, &metric)) {
            printf("  %08lx  by %08lx  %u ms on the air\n", (unsigned long)destinations[i].id,
                   (unsigned long)next, metric);
        }
    }
}

/* --- The self-test: a handshake between two nodes in this board's memory ---------------------- */

/* The board has one radio and, on a bench with one board, nobody to talk to. This runs the same
 * code two boards would, handing each node's frames to the other, to show that it works on this
 * chip and how long the arithmetic takes. Nothing goes on the air, and nothing is saved. */
struct memory_store {
    bool have_identity, have_session;
    uint8_t identity[36];
    uint8_t session[DEMO_RECORD]; /* the first session's record: the self-test makes one */
};

static bool memory_slot(struct memory_store *m, const char *key, size_t len, void **slot,
                        bool **have) {
    bool identity = strcmp(key, "identity") == 0;
    if (!identity && strcmp(key, "session") != 0) {
        return false; /* another session's record: there is none, and none is made */
    }
    *slot = identity ? (void *)m->identity : (void *)m->session;
    *have = identity ? &m->have_identity : &m->have_session;
    return len == (identity ? sizeof m->identity : sizeof m->session);
}

static bool memory_load(void *ctx, const char *key, void *buf, size_t len) {
    void *slot;
    bool *have;
    if (!memory_slot(ctx, key, len, &slot, &have) || !*have) {
        return false;
    }
    memcpy(buf, slot, len);
    return true;
}

static bool memory_save(void *ctx, const char *key, const void *buf, size_t len) {
    void *slot;
    bool *have;
    if (!memory_slot(ctx, key, len, &slot, &have)) {
        return false;
    }
    memcpy(slot, buf, len);
    *have = true;
    return true;
}

static void selftest(void) {
    /* Two nodes, borrowed from the heap while the test runs rather than kept for it: the classic
     * ESP32 has too little static RAM to hold them besides the node's own. Each has room for the
     * one session the test makes, not a board's DEMO_PEERS: with those, the two came to some
     * 33 KB, more than an nRF52840 has left once the node has its own. */
    struct selftest_memory {
        struct memory_store flash[2];
        struct demo node[2];
        struct {
            struct demo_state s;
            uint32_t id;
            tern_time aged;
        } slot[2];
        uint8_t msg[TERN_UNICAST_MAX_PLAINTEXT];
    } *m = calloc(1, sizeof *m);
    if (m == NULL) {
        printf("selftest: no memory for it\n");
        return;
    }
    struct memory_store *flash = m->flash;
    struct demo *node = m->node;
    uint8_t *msg = m->msg;
    static const char *const step[] = {"respond to message_1", "message_2 to message_3",
                                       "message_3 to message_4", "accept message_4"};
    struct demo_received got;
    uint8_t frame[TERN_CONTACT_MAX_FRAME];
    size_t len = 0;
    bool ok = true;
    tern_time t0 = board_now(), t;

    for (int i = 0; i < 2; i++) {
        struct demo_store st = {&flash[i], memory_load, memory_save, board_random};
        struct demo_room room = {&m->slot[i].s, &m->slot[i].id, &m->slot[i].aged, 1};
        ok = demo_start(&node[i], room, &st, 1000000000LL) && ok;
    }
    printf("selftest: two identities in %lld ms\n", (long long)((board_now() - t0) / 1000000));

    t = board_now();
    ok = ok && demo_contact(&node[0], node[1].id.address, 0, frame, &len) == DEMO_OK;
    printf("selftest: %-24s %4lld ms, %u-byte frame\n", "start",
           (long long)((board_now() - t) / 1000000), (unsigned)len);
    for (int i = 0; ok && i < 4; i++) {
        /* message_1 and message_3 go to the responder, node 1; the others come back. */
        t = board_now();
        enum demo_heard h = demo_receive(&node[i % 2 ? 0 : 1], 0, frame, len, msg, &got);
        ok = h == (i < 2 ? DEMO_HEARD_CONTACT : DEMO_HEARD_PAIRED);
        printf("selftest: %-24s %4lld ms, %u-byte frame\n", step[i],
               (long long)((board_now() - t) / 1000000), (unsigned)got.reply_len);
        memcpy(frame, got.reply, got.reply_len);
        len = got.reply_len;
    }
    for (int i = 0; ok && i < 2; i++) {
        /* A message each way, in the session the handshake made, and its acknowledgement. */
        uint8_t hello[5 + TERN_UNICAST_OVERHEAD];
        ok = demo_seal(&node[i], 0, (const uint8_t *)"hello", 5, hello) == DEMO_OK &&
             demo_receive(&node[1 - i], 0, hello, sizeof hello, msg, &got) == DEMO_HEARD_MESSAGE &&
             got.msg_len == 5 && memcmp(msg, "hello", 5) == 0 && got.acks == 1 &&
             demo_acked(&node[i], 0, 0, got.ack[0], sizeof got.ack[0]);
    }
    printf("selftest: %s, in %lld ms; %u bytes of this task's stack never used\n",
           ok ? "passed" : "FAILED", (long long)((board_now() - t0) / 1000000),
           (unsigned)plat_stack_unused());
    memset(m, 0, sizeof *m); /* the keys, gone before the memory is given back */
    free(m);
}

/* 'screen' says how long the screen stays on and whether it shows the bench pages; 'screen sleep
 * <seconds>' changes the first, 0 for never, and 'screen bench on|off' the second. */
static void screen_command(const char *rest) {
    unsigned long s;
    char extra;
    struct settings next = settings;
    if (rest[0] == '\0') {
        /* as it is */
    } else if (sscanf(rest, " sleep %lu %c", &s, &extra) == 1 && s <= UINT16_MAX) {
        next.screen_sleep = (uint16_t)s;
    } else if (strcmp(rest, " bench on") == 0) {
        next.screen_flags |= SCREEN_BENCH;
    } else if (strcmp(rest, " bench off") == 0) {
        next.screen_flags &= ~SCREEN_BENCH;
    } else {
        printf("screen sleep <seconds>, 0 to %u, or 0 for never; screen bench on|off\n",
               (unsigned)UINT16_MAX);
        return;
    }
    if (rest[0] != '\0') {
        if (!store_save(NULL, "settings", &next, sizeof next)) {
            printf("not saved: the flash refused it\n");
            return;
        }
        settings = next;
        screen_due = 0;
        screen_wake();
    }
    printf("the bench pages are %s\n",
           settings.screen_flags & SCREEN_BENCH ? "after the others" : "not shown");
    if (settings.screen_sleep == 0) {
        printf("the screen stays on\n");
    } else {
        printf("the screen sleeps %u s after a press, a message or a pairing; a press wakes it\n",
               (unsigned)settings.screen_sleep);
    }
}

/* 'ignore': for testing on one desk, the routing ids whose routing frames this board does not
 * hear. Two boards that ignore each other route through a third. */
static void ignore_command(const char *arg) {
    if (strcmp(arg, "off") == 0) {
        memset(ignored, 0, sizeof ignored);
        printf("ignoring nobody: every neighbour is heard again\n");
        return;
    }
    if (arg[0] != '\0') {
        char *end;
        unsigned long id = strtoul(arg, &end, 16);
        int free_at = -1;
        if (end == arg || *end != '\0' || id == 0 || id == 0xFFFFFFFFul) {
            printf("ignore what? A routing id, eight hex digits, or 'off'\n");
            return;
        }
        for (int i = 0; i < IGNORED; i++) {
            free_at = (ignored[i] == 0 || ignored[i] == id) && free_at < 0 ? i : free_at;
        }
        if (free_at < 0) {
            printf("ignoring %d already: 'ignore off' first\n", IGNORED);
            return;
        }
        ignored[free_at] = (uint32_t)id;
        printf("FOR TESTING: ignoring %08lx's routing frames until 'ignore off' or a restart. "
               "Have it ignore this board too; their routes then go through another.\n",
               id);
    }
    printf("ignoring:");
    int n = 0;
    for (int i = 0; i < IGNORED; i++) {
        if (ignored[i] != 0) {
            printf(" %08lx", (unsigned long)ignored[i]);
            n++;
        }
    }
    printf("%s\n", n ? "" : " nobody");
}

static void command(char *line) {
    if (doze.dozing && line[0] != '\0') {
        radio_wake(); /* a command may set the radio up: it is awake for it */
    }
    if (bench_command(line)) {
        return;
    }
    if (bench && (strncmp(line, "contact ", 8) == 0 || strncmp(line, "send ", 5) == 0 ||
                  strcmp(line, "accept") == 0)) {
        printf("not on the bench, where only test frames are sent: 'bench off' first\n");
        return;
    }
    if (strncmp(line, "contact ", 8) == 0) {
        uint8_t peer[TERN_ADDRESS_LEN], frame[TERN_CONTACT_MAX_FRAME];
        size_t len;
        if (!tern_address_read(&line[8], peer)) {
            printf("'%s' is not an address: sixty-four hex digits, or its link, as 'status' "
                   "shows\n",
                   &line[8]);
            return;
        }
        enum demo_result r = demo_contact(&demo, peer, board_now(), frame, &len);
        if (r != DEMO_OK) {
            printf("no contact made: %s\n", result_text(r));
            return;
        }
        if (contacting) {
            /* It takes the place of a handshake a message was waiting on, which is not coming. */
            contacting = false;
            link_unreachable(&companion, contacting_peer);
        }
        if (!send_contact(frame, len, INT8_MIN)) {
            contact_gave_up();
        }
    } else if (strcmp(line, "accept") == 0) {
        demo_accept(&demo, board_now() + ACCEPT_S * 1000000000LL);
        printf("for %d s, a board that is not yet one of this one's peers may make contact\n",
               ACCEPT_S);
    } else if (strcmp(line, "peers") == 0) {
        peers();
    } else if (strncmp(line, "to ", 3) == 0 || strncmp(line, "drop ", 5) == 0) {
        bool drop = line[0] == 'd';
        int slot = atoi(&line[drop ? 5 : 3]) - 1;
        if (slot < 0 || slot >= DEMO_PEERS || demo.s[slot].role == 0) {
            printf("no such peer: 'peers' lists them by number\n");
        } else if (!drop) {
            demo.last = slot;
            printf("'send' now goes to peer %d, ", slot + 1);
            print_address(demo.s[slot].peer);
            printf("\n");
        } else {
            uint8_t address[TERN_ADDRESS_LEN];
            memcpy(address, demo.s[slot].peer, TERN_ADDRESS_LEN);
            if (!demo_forget(&demo, slot)) {
                printf("not dropped: the flash would not forget the session, so it is kept\n");
                return;
            }
            pending_drop(slot, true);
            link_session_changed(&companion, address);
            printf("dropped: this board no longer has a session with ");
            print_address(address);
            printf(". That board still thinks it has one, until it makes contact again.\n");
        }
    } else if (strncmp(line, "send ", 5) == 0) {
        send(&line[5]);
    } else if (strcmp(line, "groups") == 0) {
        groups_list();
    } else if (strncmp(line, "group ", 6) == 0) {
        group_command(&line[6]);
    } else if (strcmp(line, "status") == 0) {
        status();
    } else if (strcmp(line, "routes") == 0) {
        routes();
    } else if (strcmp(line, "look") == 0) {
        if (link_look(NULL) != 0) {
            printf("not asked: this board asked for cards less than %d minutes ago\n",
                   (int)(TERN_CARD_ASK_GAP / TERN_S(60)));
        } else {
            printf("asking the nodes in earshot for their cards: each that comes is shown\n");
        }
    } else if (strncmp(line, "trace ", 6) == 0) {
        char *end;
        unsigned long to = strtoul(&line[6], &end, 16);
        if (end == &line[6] || *end != '\0') {
            printf("trace what? A routing id, eight hex digits, as 'routes' lists them\n");
        } else {
            /* A new ref each time: the link takes a TRACE with the ref of one it remembers as
             * that one sent again, and begins nothing. */
            struct tern_companion_msg q = {.type = TERN_C_TRACE, .routing_id = (uint32_t)to};
            (void)board_random(NULL, (uint8_t *)&q.ref, sizeof q.ref);
            if (ask(&q)) {
                printf("trace #%lu to %08lx begun\n", (unsigned long)board_answer.id, to);
            }
        }
    } else if (strcmp(line, "ignore") == 0 || strncmp(line, "ignore ", 7) == 0) {
        ignore_command(line[6] == ' ' ? &line[7] : "");
    } else if (strcmp(line, "selftest") == 0) {
        selftest();
    } else if (strncmp(line, "screen", 6) == 0) {
        screen_command(&line[6]);
    } else if (strcmp(line, "sleep") == 0 || strncmp(line, "sleep ", 6) == 0) {
        sleep_command(&line[5]);
    } else if (strcmp(line, "forget") == 0) {
        if (have_ble) {
            ble_forget();
            bonds = 0;
            printf("every Bluetooth client is forgotten, and must pair again\n");
        } else {
            printf("Bluetooth did not start\n");
        }
    } else if (line[0] != '\0') {
        const char *key = board_button_name();
        printf(
            "commands: contact <address>, accept, peers, to <number>, send <text>, drop "
            "<number>, groups, group ..., status, routes, trace <routing id>, look, selftest, "
            "forget (Bluetooth clients), screen sleep <seconds>, screen bench on|off, sleep [on "
            "<seconds> [listen] | off].%s%s%s For the "
            "bench: bench on|off, sync <hex>, power <dBm>, freq <Hz>, "
            "sf <n>, bw <Hz>, beacon <count> <ms>, counts [reset], ignore [<routing id> | off].\n",
            key != NULL ? " Holding " : "", key != NULL ? key : "",
            key != NULL ? " on a bench page sends a ping." : "");
    }
}

/* A byte of typed text. */
static void console_text(void *ctx, uint8_t c) {
    static char line[CONSOLE_LINE];
    static size_t used;
    (void)ctx;
    if (c == '\r' || c == '\n') {
        if (used > 0 || c == '\n') {
            printf("\n");
            line[used] = '\0';
            command(line);
            used = 0;
        }
    } else if ((c == 0x08 || c == 0x7F) && used > 0) {
        used--;
        printf("\b \b");
    } else if (c >= 0x20 && used < CONSOLE_LINE - 1) {
        line[used++] = (char)c;
        putchar(c);
    }
}

__attribute__((noreturn)) static void turn_off(enum ui_off why);
static void present(struct scene *sc);
static void screen_flush(void);

/* A setting that takes a restart is applied once its answer has gone: out of the console, and given
 * a moment to leave as a notification. OFF is the same, but for what the board does after. */
/* Whether every answer to an owner has been delivered or given up, or long enough has passed since
 * the restart was asked for: a restart before the answer is out would leave the owner asking. */
static bool answers_out(void) {
    if (restart_asked_at != 0 && board_now() - restart_asked_at >= MANAGE_RESTART_WAIT) {
        return true;
    }
    for (size_t i = 0; i < LINK_MESSAGES; i++) {
        const struct link_message *x = &companion.messages[i];
        if (x->used && (x->kind == LINK_KIND_ANSWER || x->kind == LINK_KIND_NOTICE) &&
            (x->state == TERN_C_WAITING || x->state == TERN_C_SENT)) {
            if (restart_asked_at == 0) {
                restart_asked_at = board_now();
            }
            return false;
        }
    }
    return true;
}

/* A setting on trial that no owner confirmed in time: the settings it replaced come back, by a
 * restart, which applies any of them. */
static void poll_trial(void) {
    if (!trial.on || board_now() < trial_end) {
        return;
    }
    printf("no owner was heard from in %u s: the setting on trial goes back\n",
           (unsigned)(TERN_MANAGE_TRIAL / TERN_S(1)));
    trial.on = 0;
    if (!store_save(NULL, "settings", &trial.old, sizeof trial.old) ||
        !store_save(NULL, "trial", &trial, sizeof trial)) {
        printf("flash took no record: trying again\n");
        trial.on = 1;
        trial_end = board_now() + TERN_S(10);
        return;
    }
    restart_due = RESTART_NOW;
}

static void restart_if_due(void) {
    if (wipe_due) {
        /* Nothing is saved first: all of it goes. The answer is the one frame the client must
         * have, as for OFF. */
        printf("a client asked: erasing this board and starting again, with a new address\n");
        fflush(stdout);
        board_console_flush(500);
        if (have_ble && !ble_flush(5000)) {
            printf("bluetooth: the answer to WIPE may not have reached the client\n");
        }
        if (have_screen) {
            SCENE(sc);
            ui_erasing(sc);
            present(sc);
            screen_flush();
            board_screen_show(true); /* before the restart cuts its supply */
        }
        plat_sleep_ms(200);
        plat_erase_and_restart();
    }
    if (bootloader_due) {
        (void)link_keep_writers(&companion);
        printf("a client asked for an update: restarting into the bootloader, which takes it over "
               "Bluetooth\n");
        fflush(stdout);
        board_console_flush(500);
        /* As for OFF: the answer is the one frame the client must have before the link drops. */
        if (have_ble && !ble_flush(5000)) {
            printf("bluetooth: the answer to UPDATE_BOOTLOADER may not have reached the client\n");
        }
        if (have_screen) {
            SCENE(sc);
            ui_bootloader(sc);
            present(sc);
            screen_flush();
            board_screen_show(true);
        }
        plat_sleep_ms(200);
        plat_update_by_bootloader();
    }
    if (off_due) {
        (void)link_keep_writers(&companion);
        const char *key = board_button_name();
        printf("a client asked: turning off. %s%sRESET turns it on again.\n",
               key != NULL ? key : "", key != NULL ? " or " : "");
        fflush(stdout);
        board_console_flush(500);
        /* The answer may still be queued for Bluetooth, behind news, if the stack had no buffer
         * for it: it is the one frame the client must have. Five seconds outlasts the longest
         * connection interval Bluetooth allows, four, and keeps within the QUIET the specification
         * gives a node to turn off in. Past that the board turns off anyway, as it was asked: a
         * client with no answer takes it as gone, and one that asks again is not answered. */
        if (have_ble && !ble_flush(5000)) {
            printf("bluetooth: the answer to OFF may not have reached the client\n");
        }
        plat_sleep_ms(200);
        turn_off(UI_OFF_ASKED);
    }
    if ((restart_due == RESTART_NOW ||
         (restart_due == RESTART_QUIET &&
          board_now() - link_answered_at(&companion) >= (tern_time)RESTART_QUIET_MS * 1000000)) &&
        answers_out()) {
        (void)link_keep_writers(&companion); /* whatever flash did not take */
        printf("restarting to apply a setting\n");
        fflush(stdout);
        board_console_flush(500);
        plat_sleep_ms(200);
        plat_restart();
    }
}

/* Bluetooth, and the randomness keys are made from: on some chips the one depends on the other
 * (plat_bluetooth_starting()). */
_Static_assert(PASSKEY_RANDOM == BLE_PASSKEY_RANDOM, "one spelling of a random passkey");
_Static_assert(UI_BATTERY_UNKNOWN == POWER_UNKNOWN, "one spelling of a battery not known");
/* The name Bluetooth advertises, into `name` (BLE_NAME_MAX bytes and a NUL), which it returns.
 * While the node sends cards, the name they carry, which is on the air already, cut to fit on a
 * whole character. Otherwise "Tern" and a tag from bytes drawn at random the first time and kept
 * until the board is erased, so that it reads the same from one start to the next. Each byte
 * gives one of 32 characters, with no I, L, O or U to be taken for another. */
static char *make_ble_name(char *name) {
    if (settings.cards && settings.card_name_len > 0) {
        size_t n =
            tern_companion_utf8_prefix(settings.card_name, settings.card_name_len, BLE_NAME_MAX);
        memcpy(name, settings.card_name, n);
        name[n] = '\0';
        return name;
    }
    static const char digits[] = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";
    uint8_t tag[BLE_TAG_LEN];
    if (!plat_store_load("btag", tag, sizeof tag)) {
        if (!plat_random(tag, sizeof tag)) {
            snprintf(name, BLE_NAME_MAX + 1, "Tern");
            return name;
        }
        if (!plat_store_save("btag", tag, sizeof tag)) {
            printf("bluetooth: the name's tag was not saved; the next start draws another\n");
        }
    }
    char *p = name + snprintf(name, BLE_NAME_MAX + 1, "Tern ");
    for (size_t i = 0; i < BLE_TAG_LEN; i++) {
        *p++ = digits[tag[i] % (sizeof digits - 1)];
    }
    *p = '\0';
    return name;
}

/* The passkey Bluetooth pairs with: the one a client set, or the default, which on a board with no
 * screen to show a new one is TERN_C_PASSKEY_SCREENLESS (draft/companion.md, "Bluetooth LE"). */
static uint32_t ble_key(void) {
    return settings.passkey == PASSKEY_RANDOM && !have_screen ? TERN_C_PASSKEY_SCREENLESS
                                                              : settings.passkey;
}

/* Opens the pairing window for PAIR_WINDOW_S from now: someone is at the board. */
static void pair_window_open(void) {
    bool was = pair_until != 0;
    pair_until = board_now() + (tern_time)PAIR_WINDOW_S * 1000000000LL;
    if (!was && have_ble && !have_screen) {
        printf("bluetooth: a phone may pair for the next %d s\n", PAIR_WINDOW_S);
    }
}

/* Whether a pairing with a passkey the board does not show may begin now: in the window, or with a
 * passkey a client set while nothing is bonded (draft/companion.md, "Being at the node"). */
static void pair_window_poll(void) {
    if (pair_until != 0 && board_now() >= pair_until) {
        pair_until = 0;
        if (have_ble && !have_screen) {
            printf("bluetooth: the pairing window has closed; press the button, or turn the board "
                   "off and on, to pair another phone\n");
        }
    }
    if (have_ble) {
        ble_pairable(pair_until != 0 || (settings.passkey != PASSKEY_RANDOM && bonds == 0));
    }
}

static void start_bluetooth(void) {
    char name[BLE_NAME_MAX + 1];
    make_ble_name(name);
    plat_bluetooth_starting();
    have_ble = ble_start(name, ble_key(), have_screen);
    plat_bluetooth_started(have_ble);
    if (!have_ble) {
        printf("Bluetooth did not start; the USB port is the only companion link\n");
        return;
    }
    bonds = ble_paired();
    if (plat_started_by_hand()) {
        pair_window_open();
    }
    pair_window_poll();
    printf("bluetooth: seen by phones as \"%s\"%s\n", name,
           settings.passkey == PASSKEY_RANDOM && !have_screen ? ", passkey 123456 until one is set"
                                                              : "");
}

/* A companion frame on the USB port. */
static void console_frame(void *ctx, const uint8_t *frame, size_t len) {
    (void)ctx;
    link_receive(&companion, LINK_SERIAL, board_now(), frame, len);
    restart_if_due();
}

/* What Bluetooth reported: a client paired, wrote a frame or went, or a passkey to show. */
static void poll_ble(void) {
    static struct ble_event e;
    while (ble_poll(&e)) {
        switch (e.kind) {
        case BLE_OPEN:
            pairing_passkey = PAIRING_NONE;
            link_open(&companion, LINK_BLE, 0, e.mtu);
            phone = true;
            screen_due = 0;
            printf("bluetooth: a client connected\n");
            break;
        case BLE_MTU:
            link_mtu(&companion, LINK_BLE, e.mtu);
            break;
        case BLE_FRAME:
            link_receive(&companion, LINK_BLE, board_now(), e.frame, e.len);
            restart_if_due();
            break;
        case BLE_CLOSE:
            pairing_passkey = PAIRING_NONE;
            link_close(&companion, LINK_BLE);
            phone = false;
            screen_due = 0;
            printf("bluetooth: the client went\n");
            break;
        case BLE_PASSKEY:
            pairing_passkey = e.passkey;
            screen_due = 0;
            screen_wake();
            printf("bluetooth: pairing; the passkey is on the screen\n");
            break;
        case BLE_PAIRED:
            bonds = ble_paired();
            if (pairing_passkey != PAIRING_NONE) {
                pairing_passkey = PAIRING_NONE;
                screen_due = 0;
                screen_wake();
            }
            break;
        }
    }
}

#if TERN_LINK_APP
/* The hosted application's link (app_link.h): a client over an in-memory link, with no lapse - it
 * goes only when it says so - and no MTU, as a byte stream has none. */
static void poll_app(void) {
    static struct app_link_event e;
    while (app_link_poll(&e)) {
        switch (e.kind) {
        case APP_LINK_OPEN:
            link_open(&companion, LINK_APP, 0, 0);
            printf("app: connected\n");
            break;
        case APP_LINK_FRAME:
            link_receive(&companion, LINK_APP, board_now(), e.frame, e.len);
            restart_if_due();
            break;
        case APP_LINK_CLOSE:
            link_close(&companion, LINK_APP);
            printf("app: the application went\n");
            break;
        }
    }
}
#endif

static void poll_console(void) {
    pair_window_poll();
    static const struct tern_companion_sink sink = {NULL, console_frame, console_text};
    uint8_t c;
    while (board_console_read(&c)) {
        tern_companion_push(&parser, board_now(), c, &sink);
        fflush(stdout);
    }
    tern_companion_idle(&parser, board_now(), &sink);
    link_tick(&companion, board_now());
}

/* --- The bench screen ------------------------------------------------------------------------- */

/* The board as the screen shows it (status.h). */
static void fill_status(struct node_status *st) {
    tern_time now = board_now();
    memset(st, 0, sizeof *st);
    st->id = route.id;
    st->relay = route.config.relay;
    st->region = region->name;
    st->off_profile = off_profile;
    st->freq_hz = cfg.freq_hz;
    st->bw_hz = cfg.mod.bw_hz;
    st->sf = cfg.mod.sf;
    st->dbm = cfg.tx_power_dbm;
    st->uptime_s = (uint32_t)(now / 1000000000LL);
    st->air_total_ms = air_total / 1000000;
    st->limited = region->duty_ppm < TERN_DUTY_UNLIMITED;
    if (st->limited) {
        st->air_used_ms = tern_duty_used(&duty, now) / 1000000;
        st->air_limit_ms = duty.limit / 1000000;
        st->window_s = region->duty_window_s;
    }
    st->frames_out = frames_out;
    st->frames_in = frames_in;

    /* Neighbours whose link is up are listed first. */
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < NEIGHBOURS; i++) {
            const struct tern_route_neighbour *n = &neighbours[i];
            if (!n->used || n->up != (pass == 0)) {
                continue;
            }
            st->heard++;
            st->up += n->up;
            if (st->n_neighbours < STATUS_LISTED) {
                st->neighbours[st->n_neighbours++] = (struct status_neighbour){
                    .id = n->id,
                    .relay = n->relay,
                    .up = n->up,
                    .floor_dbm = (int16_t)(n->floor / 16),
                    .spare_db = n->theirs != 0 ? (int16_t)(n->theirs - 128) : INT16_MIN,
                };
            }
        }
    }
    for (size_t i = 0; i < destinations_n; i++) {
        uint32_t next;
        uint16_t metric;
        if (!destinations[i].used || !tern_route_next(&route, destinations[i].id, &next, &metric)) {
            continue;
        }
        st->routed++;
        if (st->n_routes < STATUS_LISTED) {
            st->routes[st->n_routes++] = (struct status_route){
                .dest = destinations[i].id, .next = next, .metric_ms = metric};
        }
    }

    const struct demo_state *to = demo.last >= 0 ? &demo.s[demo.last] : NULL;
    st->session = to != NULL;
    st->peers = (uint8_t)demo_peers(&demo);
    st->contacting = demo.h.phase == DEMO_INITIATING || demo.h.phase == DEMO_RESPONDING;
    st->peer = to == NULL ? 0
                          : (uint32_t)to->peer[0] << 24 | (uint32_t)to->peer[1] << 16 |
                                (uint32_t)to->peer[2] << 8 | to->peer[3];
    st->sent = to == NULL ? 0 : to->sent;
    st->received = to == NULL ? 0 : to->heard;
    st->have_last = last_at != 0;
    memcpy(st->last, last_text, sizeof st->last);
    st->last_s = (uint32_t)((now - last_at) / 1000000000LL);
}

/* --- The user's screen ------------------------------------------------------------------------ */

static int screen_pages(void) {
    return UI_PAGES + (settings.screen_flags & SCREEN_BENCH ? STATUS_PAGES : 0);
}

/* The page a press shows after `page`: the next of the main pages, and after More the bench
 * screen's if they are on, and round to Home again; from a page More opened, More. */
static int next_page(int page) {
    if (page >= UI_MAIN && page < UI_PAGES) {
        return UI_MORE;
    }
    if (page == UI_MORE) {
        return screen_pages() > UI_PAGES ? UI_PAGES : UI_HOME;
    }
    if (page > UI_MORE) {
        return page + 1 < screen_pages() ? page + 1 : UI_HOME;
    }
    return page + 1;
}

/* The nodes the Nearby page has room for: fewer on a colour panel, whose lines are taller. */
static int nearby_rows(void) { return colour ? UI_NEARBY_ROWS_COLOUR : UI_NEARBY_ROWS; }

/* The link's messages, newest first: where each is in its list. */
static size_t newest_first(uint8_t order[LINK_MESSAGES]) {
    size_t n = 0;
    for (size_t i = 0; i < LINK_MESSAGES; i++) {
        if (!companion.messages[i].used || !link_for_user(companion.messages[i].kind)) {
            continue;
        }
        size_t at = n++;
        while (at > 0 && companion.messages[order[at - 1]].id < companion.messages[i].id) {
            order[at] = order[at - 1];
            at--;
        }
        order[at] = (uint8_t)i;
    }
    return n;
}

/* Whom an address is to the user: the name they saved it as, or failing that the start of the
 * address, as the This node page shows it. */
static void name_of(const uint8_t address[TERN_ADDRESS_LEN], char out[UI_NAME + 1]) {
    for (size_t i = 0; i < LINK_CONTACTS; i++) {
        const struct link_contact *k = &companion.contacts[i];
        if (k->used && memcmp(k->address, address, TERN_ADDRESS_LEN) == 0 && k->name_len > 0) {
            size_t len = k->name_len < UI_NAME ? k->name_len : UI_NAME;
            memcpy(out, k->name, len);
            out[len] = '\0';
            return;
        }
    }
    snprintf(out, UI_NAME + 1, "%02X%02X%02X%02X", address[0], address[1], address[2], address[3]);
}

/* Whom a routing id is to the user: the contact whose address gives that id, by their name or
 * address, or failing that `bare` and the id itself. A group message's writer is named so, from
 * the id it claims: a claim, as the group draft says, since anyone with the group's key can write
 * any id. */
static void node_named(uint32_t id, const char *bare, char out[UI_NAME + 1]) {
    for (size_t i = 0; i < LINK_CONTACTS; i++) {
        const struct link_contact *k = &companion.contacts[i];
        if (k->used && link_contact_id(&companion, i) == id) {
            name_of(k->address, out);
            return;
        }
    }
    snprintf(out, UI_NAME + 1, "%s%08lX", bare, (unsigned long)id);
}

/* Whom a message is with, as the Messages page names it: a group by the user's name for it, and
 * anything else by its address. */
static void with_whom(const struct link_message *x, char out[UI_NAME + 1]) {
    if (x->kind != LINK_KIND_GROUP) {
        name_of(x->address, out);
        return;
    }
    snprintf(out, UI_NAME + 1, "a group");
    for (size_t i = 0; i < LINK_GROUPS; i++) {
        const struct link_group *g = &companion.groups[i];
        if (g->used && memcmp(g->id, x->group, sizeof g->id) == 0 && g->name_len > 0) {
            size_t len = g->name_len < UI_NAME ? g->name_len : UI_NAME;
            memcpy(out, g->name, len);
            out[len] = '\0';
        }
    }
}

static bool unread(const struct link_message *x) {
    return x->state == TERN_C_RECEIVED && !(x->flags & TERN_C_READ_FLAG);
}

/* The seconds the page shown has left of asking to be sure, rounded up, or 0 if it is not asking:
 * it stops at CONFIRM_S, or once another page is shown. */
static unsigned confirm_left(void) {
    tern_time left = confirm_until - board_now();
    if (confirm_page != screen_page || left <= 0) {
        confirm_page = -1;
        return 0;
    }
    return (unsigned)((left + 999999999) / 1000000000);
}

#if TERN_KEYBOARD
/* Whom a new message can go to: the contacts that are kept, and then the groups held. */
static size_t target_count(void) {
    size_t k = 0;
    for (size_t i = 0; i < LINK_CONTACTS; i++) {
        k += companion.contacts[i].used;
    }
    for (size_t i = 0; i < LINK_GROUPS; i++) {
        k += companion.groups[i].used;
    }
    return k;
}

/* The `k`th of them: its address, or its group's id and zeros, and its name. False past the
 * last. */
static bool target(size_t k, uint8_t to[TERN_ADDRESS_LEN], char who[UI_NAME + 1], bool *group) {
    memset(to, 0, TERN_ADDRESS_LEN);
    for (size_t i = 0; i < LINK_CONTACTS; i++) {
        const struct link_contact *c = &companion.contacts[i];
        if (c->used && k-- == 0) {
            memcpy(to, c->address, TERN_ADDRESS_LEN);
            name_of(c->address, who);
            *group = false;
            return true;
        }
    }
    for (size_t i = 0; i < LINK_GROUPS; i++) {
        const struct link_group *g = &companion.groups[i];
        if (g->used && k-- == 0) {
            struct link_message like = {.kind = LINK_KIND_GROUP};
            memcpy(like.group, g->id, sizeof like.group);
            memcpy(to, g->id, sizeof g->id);
            with_whom(&like, who);
            *group = true;
            return true;
        }
    }
    return false;
}

#endif
/* The node as the user's pages show it (ui.h). */
static void fill_ui(struct ui_node *u) {
    tern_time now = board_now();
    uint32_t clock = clock_now();
    uint8_t order[LINK_MESSAGES];
    memset(u, 0, sizeof *u);
    u->region = region->name;
    u->version = CONFIG_TERN_VERSION;
    u->relay = route.config.relay;
    u->dbm = cfg.tx_power_dbm;
    memcpy(u->address, demo.id.address, TERN_ADDRESS_LEN);
    u->bench = bench;
    u->button = board_button_name();
    u->battery = power_percent_on(battery_mv, board_external_power());
    u->charging = watch.charging;
    u->phone = phone;
    u->bluetooth = have_ble;
    u->ble_name = have_ble ? ble_advertised() : NULL;
    unsigned paired = have_ble ? ble_paired() : 0;
    u->paired = (uint8_t)(paired > UINT8_MAX ? UINT8_MAX : paired);
    u->confirm_s = (uint8_t)confirm_left();
    u->menu = screen_page == UI_MORE ? menu_choice : -1;
    /* The neighbours, most recently heard first, and of them the ones the Nearby page shows. */
    uint8_t heard[NEIGHBOURS];
    for (int i = 0; i < NEIGHBOURS; i++) {
        if (!neighbours[i].used) {
            continue;
        }
        size_t at = u->nearby++;
        while (at > 0 && neighbours[heard[at - 1]].heard < neighbours[i].heard) {
            heard[at] = heard[at - 1];
            at--;
        }
        heard[at] = (uint8_t)i;
    }
    if (nearby_first >= u->nearby) {
        nearby_first = 0; /* past the last: round to the first again */
    }
    u->nearby_first = nearby_first;
    for (size_t k = nearby_first; k < u->nearby && u->nearby_n < nearby_rows(); k++) {
        const struct tern_route_neighbour *g = &neighbours[heard[k]];
        struct ui_neighbour *v = &u->neighbour[u->nearby_n++];
        tern_time ago = (now - g->heard) / 1000000000LL;
        /* The id alone, with no "node " before it: the list's heading says what they are, and a
         * line has room for little more than a name beside the signal. */
        node_named(g->id, "", v->name);
        v->snr_db = (int8_t)(snr_of(g->id) / 4);
        v->ago_s = (uint32_t)(ago < 0 ? 0 : ago > UINT32_MAX ? UINT32_MAX : ago);
    }
    for (size_t i = 0; i < destinations_n; i++) {
        uint32_t next;
        uint16_t metric;
        if (destinations[i].used && tern_route_next(&route, destinations[i].id, &next, &metric)) {
            u->reachable++;
        }
    }
    u->air_total_ms = air_total / 1000000;
    u->limited = region->duty_ppm < TERN_DUTY_UNLIMITED;
    if (u->limited) {
        u->air_used_ms = tern_duty_used(&duty, now) / 1000000;
        u->air_limit_ms = duty.limit / 1000000;
        u->window_s = region->duty_window_s;
        u->wait_ms = duty_wait_ms(now);
    }

    size_t n = newest_first(order);
    u->messages = (uint8_t)n;
    for (size_t k = 0; k < n; k++) {
        const struct link_message *x = &companion.messages[order[k]];
        if (unread(x) && u->unread++ == 0) {
            with_whom(x, u->from);
            u->from_group = x->kind == LINK_KIND_GROUP;
        }
        if (x->state == TERN_C_WAITING || x->state == TERN_C_SENT) {
            u->waiting++;
        }
    }
    if (message_shown >= n) {
        message_shown = 0; /* past the oldest: round to the newest again */
    }
    u->shown = message_shown;
    if (n > 0) {
        const struct link_message *x = &companion.messages[order[message_shown]];
        struct ui_message *m = &u->message;
        m->received = x->state == TERN_C_RECEIVED;
        m->unread = unread(x);
        m->group = x->kind == LINK_KIND_GROUP;
        with_whom(x, m->who);
        if (m->group && m->received) {
            /* What the writer claimed, which the screen says (draft/groups.md, Receiving). */
            node_named(x->from, "node ", m->writer);
        }
        m->aged = clock != 0 && x->time != 0 && clock >= x->time;
        m->ago_s = m->aged ? clock - x->time : 0;
        m->state = x->state;
        m->reason = x->reason;
        m->wait_s = x->wait;
        if (x->kind == LINK_KIND_INVITE) {
            /* An invite's text is its group's name: said to be one, since it is not words. */
            int len = snprintf((char *)m->text, sizeof m->text, "Invite to the group \"%.*s\"",
                               (int)x->text_len, (const char *)x->text);
            m->text_len = (uint8_t)(len < (int)sizeof m->text ? len : (int)sizeof m->text - 1);
        } else {
            m->text_len = x->text_len;
            memcpy(m->text, x->text, x->text_len);
        }
    }
#if TERN_KEYBOARD
    u->keyboard = board_has_keyboard();
    u->picking = picking.on;
    if (picking.on) {
        size_t k = target_count();
        if (picking.chosen >= k) {
            picking.chosen = 0;
        }
        u->pick_n = (uint8_t)k;
        u->pick_chosen = picking.chosen;
        u->pick_first = (uint8_t)(picking.chosen / UI_PICK_ROWS * UI_PICK_ROWS);
        for (size_t i = u->pick_first; i < k && u->pick_rows < UI_PICK_ROWS; i++) {
            uint8_t to[TERN_ADDRESS_LEN];
            (void)target(i, to, u->pick[u->pick_rows].name, &u->pick[u->pick_rows].group);
            u->pick_rows++;
        }
    }
    u->composing = draft.on;
    if (draft.on) {
        u->to_group = draft.group;
        memcpy(u->to, draft.who, sizeof u->to);
        u->draft_len = draft.len;
        memcpy(u->draft, draft.text, draft.len);
        u->draft_error = draft.error;
    }
#endif
    /* The groups, in the order the node holds them, and of them the one the Groups page shows,
     * with its join code only while the user has asked to see it. */
    const struct link_group *shown = NULL;
    for (size_t i = 0; i < LINK_GROUPS; i++) {
        const struct link_group *g = &companion.groups[i];
        if (g->used && u->groups++ == group_shown) {
            shown = g;
        }
    }
    if (shown == NULL && u->groups > 0) {
        group_shown = 0; /* past the last: round to the first again */
        for (size_t i = 0; shown == NULL && i < LINK_GROUPS; i++) {
            shown = companion.groups[i].used ? &companion.groups[i] : NULL;
        }
    }
    if (shown == NULL || screen_page != UI_GROUPS ||
        memcmp(shown->id, group_code_id, sizeof group_code_id) != 0) {
        group_code = false; /* off the page, or the groups changed under it: asked for again */
    }
    u->group_shown = group_shown;
    if (shown != NULL) {
        size_t len = shown->name_len < UI_NAME ? shown->name_len : UI_NAME;
        memcpy(u->group, shown->name, len);
        u->group[len] = '\0';
        if (group_code) {
            /* The name cut to what a version 3 code holds: a suggestion, for the same group. */
            tern_group_link(shown->g.secret, shown->name,
                            ui_join_name(shown->name, shown->name_len), u->join_link);
        }
    }
}

/* Someone is looking at the Messages page: the message it shows, and any before it, are read, here
 * and on every client. Not if it is not there to be seen: no screen, the screen off, or a pairing's
 * passkey over it. */
static void screen_seen(void) {
    uint8_t order[LINK_MESSAGES];
    size_t n = newest_first(order);
    if (!have_screen || screen_asleep || pairing_passkey != PAIRING_NONE ||
        screen_page != UI_MESSAGES || message_shown >= n) {
        return;
    }
    const struct link_message *x = &companion.messages[order[message_shown]];
    if (unread(x)) {
        link_read(&companion, x->id);
    }
}

/* A write the screen did not take: try again in a second, and after SCREEN_TRIES in a row, give
 * the screen up. */
static void screen_failed(void) {
    screen_retry = board_now() + 1000000000LL;
    screen_failures++;
    if (screen_failures >= SCREEN_TRIES) {
        have_screen = false;
        const char *key = board_button_name();
        printf("the screen stopped answering; carrying on without it.%s%s%s\n",
               key != NULL ? " " : "", key != NULL ? key : "",
               key != NULL ? " now sends a ping." : "");
    }
}

/* Something to see: the screen is on, or turned on by poll_screen(), for screen_sleep more. */
static void screen_wake(void) { screen_woken = board_now(); }

/* Makes `sc`, made with SCENE(), the picture: on a monochrome screen at once, and on a colour panel
 * a band at a time, as screen_send() sends them. A join code is its group's secret, so it is wiped
 * as soon as it is drawn. */
static void present(struct scene *sc) {
#if TERN_COLOUR
    if (colour) {
        band_next = 0;
        return;
    }
#endif
    mono_draw(sc, &screen);
    tern_wipe(sc->qr, sizeof sc->qr);
}

#if TERN_COLOUR
/* FNV-1a over a band's pixels: enough to tell a band that changed from one that did not. */
static uint32_t band_of(const uint16_t *px, size_t n) {
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; i++) {
        h = (h ^ px[i]) * 16777619u;
    }
    return h != 0 ? h : 1; /* 0 is a band never sent */
}
#endif

/* Sends some of the picture that changed, if any did: a page of a monochrome screen, or a band of
 * a colour panel, drawn now. 1 if it sent one, 0 if there is nothing to send, -1 if the screen did
 * not take it, which is then kept to send again. */
static int screen_send(void) {
#if TERN_COLOUR
    if (colour) {
        while (band_next * BAND_ROWS < colour_h) {
            int b = band_next++;
            int y = b * BAND_ROWS;
            struct canvas c = {.px = band_px,
                               .w = colour_w,
                               .h = colour_h,
                               .y0 = y,
                               .rows = colour_h - y < BAND_ROWS ? colour_h - y : BAND_ROWS};
            colour_draw(&on_screen, &c);
            if (band_next * BAND_ROWS >= colour_h) {
                tern_wipe(on_screen.qr, sizeof on_screen.qr); /* the last band of it drawn */
                colour_forget();
            }
            uint32_t h = band_of(band_px, (size_t)(c.w * c.rows));
            if (h == band_hash[b]) {
                continue; /* as the panel shows it already */
            }
            if (!board_screen_rows(y, c.rows, band_px)) {
                band_hash[b] = 0;
                return -1;
            }
            band_hash[b] = h;
            return 1;
        }
        return 0;
    }
#endif
    int page = display_take(&screen);
    if (page < 0) {
        return 0;
    }
    if (board_screen_page(page, screen.px[page])) {
        return 1;
    }
    screen.dirty |= (uint8_t)(1u << page);
    return -1;
}

/* Draws the page shown every SCREEN_MS, and sends at most one changed page of the picture each
 * turn of the loop, about 3 ms, so the radio is never kept waiting long. A write that fails can
 * take 50 ms (board.c), so after one the screen waits a second, and after SCREEN_TRIES in a row
 * it is given up. */
static void poll_screen(void) {
    if (!have_screen || board_now() < screen_retry) {
        return;
    }
    /* Something to see: just woken, or the boot screen just over. */
    tern_time prompt = (tern_time)PROMPT_MS * 1000000;
    board_screen_poll(board_now() - screen_woken < prompt || board_now() < boot_until + prompt);
    if (pairing_passkey != PAIRING_NONE) {
        screen_woken = board_now(); /* the passkey stays up for as long as the pairing takes */
    }
    /* Turned on or off here only, so a write the screen did not take is tried again. */
    bool on = settings.screen_sleep == 0 || board_now() < boot_until ||
              board_now() - screen_woken < (tern_time)settings.screen_sleep * 1000000000LL;
    if (on == screen_asleep) {
        if (!board_screen_power(on)) {
            screen_failed();
            return;
        }
        screen_asleep = !on;
        group_code = false; /* dark, and so no longer shown to whoever asked */
#if TERN_COLOUR
        memset(band_hash, 0, sizeof band_hash); /* what the panel shows is not to be relied on */
#endif
        screen_failures = 0;
        screen_due = 0;
    }
    if (screen_asleep) {
        return; /* the picture is brought up to date when it wakes */
    }
    if (off_shown != 0) {
        if (board_now() >= screen_due) {
            SCENE(sc);
            ui_turning_off(off_shown, sc); /* over everything: it is what PRG is doing */
            present(sc);
            screen_due = board_now() + (tern_time)SCREEN_MS * 1000000;
        }
    } else if (pairing_passkey == PAIRING_NONE && board_now() < boot_until) {
        /* the boot screen, drawn by node_main(), until it has been seen */
    } else if (board_now() >= screen_due) {
        if (screen_page >= screen_pages()) {
            screen_page = UI_HOME; /* the bench pages were turned off while one was shown */
        }
        SCENE(sc);
        if (pairing_passkey != PAIRING_NONE) {
            /* A client is pairing: the passkey to type into it, over whatever page was shown. */
            ui_pairing(pairing_passkey, sc);
        } else if (companion.update.on &&
                   board_now() - update_at < (tern_time)UPDATE_SHOWN_S * 1000000000LL) {
            ui_updating(companion.update.held, companion.update.size, sc);
        } else if (screen_page < UI_PAGES) {
            static struct ui_node u;
            if (screen_looked) {
                screen_seen();
            }
            fill_ui(&u);
            ui_scene(&u, screen_page, sc);
            tern_wipe(u.join_link, sizeof u.join_link);
        } else {
            static struct node_status st;
            char rows[STATUS_ROWS][STATUS_COLS + 1];
            const char *row[STATUS_ROWS];
            fill_status(&st);
            status_page(&st, screen_page - UI_PAGES, rows);
            for (int i = 0; i < STATUS_ROWS; i++) {
                row[i] = rows[i];
            }
            ui_rows(row, STATUS_ROWS, sc);
        }
        present(sc);
        screen_due = board_now() + (tern_time)SCREEN_MS * 1000000;
    }
    int sent = screen_send();
    if (sent > 0) {
        screen_failures = 0;
    } else if (sent < 0) {
        screen_failed();
    }
}

/* Sends the whole picture now, not a page or a band a turn: for the screens drawn outside the
 * loop. A page the screen did not take is left for poll_screen() to send again. */
static void screen_flush(void) {
    if (!have_screen) {
        return;
    }
    int sent;
    while ((sent = screen_send()) != 0) {
        if (sent < 0) {
            return;
        }
    }
    board_screen_show(false);
}

/* Turns the board off, saying why on the screen for long enough to read. Nothing need be saved
 * first: what must outlast a restart (the identity, sessions, the time on the air) is saved as it
 * changes. The messages the link keeps in memory are lost, as at any restart. Never returns. */
__attribute__((noreturn)) static void turn_off(enum ui_off why) {
    if (why == UI_OFF_EMPTY) {
        printf("the battery is empty (%u mV): turning off. It turns on again once it is "
               "charged.\n",
               (unsigned)battery_mv);
    } else if (why == UI_OFF_PRESSED) {
        printf("%s held: turning off. A press of %s turns it on again.\n", board_button_name(),
               board_button_name());
    }
    if (have_screen) {
        if (screen_asleep) {
            board_screen_power(true);
        }
        SCENE(sc);
        ui_off(why, board_button_name(), sc);
        present(sc);
        screen_flush();
        plat_sleep_ms(2000);
    }
    /* The radio, asleep, even if the board stopped before starting it (halt()), and Bluetooth off:
     * a board that waits switched on for its battery to charge would otherwise go on advertising,
     * and a client would connect to a node that answers nothing. */
    board_radio_sleep();
    if (have_ble) {
        ble_stop();
    }
    board_off(why == UI_OFF_EMPTY ? EMPTY_CHECK_S : 0);
}

/* The seconds left shown while PRG is held to turn the board off, from how long it has been held:
 * 0 before the warning, and turn_off() at the end. */
static unsigned off_seconds(tern_time held) {
    if (held < (tern_time)OFF_WARN_MS * 1000000) {
        return 0;
    }
    tern_time left = (tern_time)OFF_MS * 1000000 - held;
    if (left <= 0) {
        turn_off(UI_OFF_PRESSED);
    }
    return (unsigned)((left + 999999999) / 1000000000);
}

/* Reads the battery every BATTERY_S: a couple of milliseconds, so not often, and never while the
 * radio sends, which pulls the voltage down and would read as the charger going. Two readings in
 * a row too low to run on turn the board off. */
static void poll_battery(void) {
    static tern_time due;
    if (board_now() < due || transmitting) {
        return;
    }
    due = board_now() + (tern_time)BATTERY_S * 1000000000LL;
    battery_mv = board_battery_mv();
    power_watch(&watch, battery_mv);
    if (power_empty(&watch)) {
        turn_off(UI_OFF_EMPTY);
    }
}

/* Whether any message is unread, here or on any client. */
static bool any_unread(void) {
    for (size_t i = 0; i < LINK_MESSAGES; i++) {
        if (companion.messages[i].used && unread(&companion.messages[i])) {
            return true;
        }
    }
    return false;
}

/* Puts the LED out once a flash of it is over and nothing is on the air, and while a message is
 * unread blinks it, a moment every few seconds, for someone who has the board in sight but not
 * its screen: until the message is read, on the screen or on a client. */
static void poll_led(void) {
    static tern_time blink_next;
    tern_time now = board_now();
    if (led_until != 0) {
        if (now > led_until && !transmitting) {
            board_led(false);
            led_until = 0;
        }
        return;
    }
    if (!UNREAD_LED || transmitting || !any_unread()) {
        blink_next = 0; /* the first blink comes at once, for a message that has just come */
        return;
    }
    if (now >= blink_next) {
        board_led(true);
        led_until = now + (tern_time)UNREAD_BLINK_MS * 1000000;
        blink_next = now + (tern_time)UNREAD_EVERY_MS * 1000000;
    }
}

/* Restarts the board to be erased, as the board next starts (plat_store_start()). Nothing is saved
 * first: all of it goes. */
__attribute__((noreturn)) static void erase_and_restart(void) {
    printf("%s held on Reset: erasing this board and starting again, with a new address\n",
           board_button_name());
    if (have_screen) {
        SCENE(sc);
        ui_erasing(sc);
        present(sc);
        screen_flush();
        board_screen_show(true); /* before the restart cuts its supply */
    }
    plat_erase_and_restart();
}

static void ping(void) {
    static unsigned pings;
    char text[32];
    if (bench) {
        return; /* on the bench, only test frames are sent */
    }
    snprintf(text, sizeof text, "ping %u", ++pings);
    send(text);
}

/* Holding PRG acts on the page shown: on Messages, it shows the message before; on Nearby, the
 * next nodes; on Groups, the group's join code, and held again, the next group; on a bench page,
 * it sends a ping. On Phones and Reset, it first asks to be sure, and
 * only a second hold while it asks forgets the phones or erases the board. Elsewhere it does
 * nothing. */
static void screen_hold(void) {
    if (writing()) {
        return; /* a message being written: a press puts it away */
    }
    if (screen_page == UI_MORE) {
        /* Closed, it opens; open, it opens the page chosen, or closes again. */
        if (menu_choice < 0) {
            menu_choice = 0;
        } else if (menu_choice == UI_MENU_BACK) {
            menu_choice = -1;
        } else {
            screen_page = ui_menu_page(menu_choice);
            group_shown = 0;
            group_code = false;
            confirm_page = -1;
            screen_looked = true;
        }
        screen_due = 0;
        return;
    }
    if (screen_page == UI_PHONES || screen_page == UI_RESET) {
        bool sure = confirm_left() > 0;
        screen_due = 0;
        if (screen_page == UI_PHONES && (!have_ble || ble_paired() == 0)) {
            return; /* nothing to forget */
        }
        if (!sure) {
            confirm_page = screen_page;
            confirm_until = board_now() + (tern_time)CONFIRM_S * 1000000000LL;
            return;
        }
        confirm_page = -1;
        if (screen_page == UI_RESET) {
            erase_and_restart();
        }
        ble_forget();
        bonds = 0;
        printf("%s held on Phones: every Bluetooth client is forgotten, and must pair again\n",
               board_button_name());
        return;
    }
    if (screen_page == UI_GROUPS) {
        /* Its join code, asked for; held again, the next group, its code not shown until asked. */
        if (group_code) {
            group_shown++; /* fill_ui() goes round to the first after the last */
            group_code = false;
        } else {
            for (size_t i = 0, n = 0; i < LINK_GROUPS; i++) {
                const struct link_group *g = &companion.groups[i];
                if (g->used && n++ == group_shown) {
                    memcpy(group_code_id, g->id, sizeof group_code_id);
                    group_code = true;
                }
            }
        }
        screen_due = 0;
    } else if (screen_page == UI_MESSAGES) {
        message_shown++; /* fill_ui() goes round to the newest after the oldest */
        screen_looked = true;
        screen_due = 0;
    } else if (screen_page == UI_NEARBY) {
        nearby_first +=
            (uint16_t)nearby_rows(); /* fill_ui() goes round to the first after the last */
        screen_due = 0;
    } else if (screen_page >= UI_PAGES) {
        ping();
    }
}

/* A press shows the next page; holding PRG for HOLD_MS acts on the page, once, while it is still
 * held. A press that wakes the screen shows the Home page, and does nothing else. With no screen,
 * a press sends a ping, as it did before there was one. Held on past OFF_WARN_MS, whatever it
 * began as, it counts down to turning the board off at OFF_MS; let go before, and it does not. */
static void poll_button(void) {
#if TERN_HOSTED
    /* Hosted, the button is the application's - the T-Deck's is its trackball's press - so a press
     * is not the node's ping, nor its pairing window, nor its OFF. */
    return;
#endif
    static bool was, held, waking;
    static tern_time down, last;
    tern_time now = board_now();
    bool pressed = board_button();
    if (pressed && !was) {
        pair_window_open(); /* someone is at the board */
        down = now;
        held = false;
        waking = have_screen && (screen_asleep || now < boot_until);
        boot_until = 0;
        if (waking) {
            screen_page = UI_HOME;
            menu_choice = -1;
            screen_due = 0;
        } else {
            screen_seen(); /* someone is looking at what is shown */
        }
        screen_wake();
    } else if (pressed && off_seconds(now - down) != 0) {
        unsigned s = off_seconds(now - down);
        if (s != off_shown) {
            off_shown = s;
            screen_due = 0;
        }
        held = true; /* letting go is not a press */
        screen_wake();
    } else if (waking) {
        /* nothing until it is let go */
    } else if (have_screen && pressed && !held && now - down >= (tern_time)HOLD_MS * 1000000) {
        held = true;
        screen_hold();
    } else if (!pressed && was && !held && now - last > 300 * 1000000LL) {
        last = now;
        if (writing()) {
#if TERN_KEYBOARD
            draft.on = false; /* the message being written, or its choosing, put away */
            picking.on = false;
#endif
            screen_due = 0;
        } else if (have_screen && screen_page == UI_MORE && menu_choice >= 0) {
            menu_choice = (int8_t)((menu_choice + 1) % UI_MENU); /* the next of More's choices */
            screen_due = 0;
        } else if (have_screen) {
            int from = screen_page;
            screen_page = next_page(screen_page);
            /* Back from a page More opened, to its choice in the menu; else the menu closed. */
            menu_choice = (int8_t)(from >= UI_MAIN && from < UI_PAGES ? ui_menu_choice(from) : -1);
            message_shown = 0;
            nearby_first = 0;
            group_shown = 0;
            group_code = false; /* a join code is shown only on its page, while asked for */
            confirm_page = -1;  /* a press keeps what the page asked about */
            screen_looked = true;
            screen_due = 0;
        } else {
            ping();
        }
    }
    if (!pressed && was) {
        waking = false;
        if (off_shown != 0) {
            off_shown = 0; /* let go in time: the page it was on */
            screen_due = 0;
        }
    }
    was = pressed;
}

#if TERN_KEYBOARD
/* Starts a reply to the message the Messages page shows: to its group, or to its address. False if
 * there is none to reply to. */
static bool draft_start(void) {
    uint8_t order[LINK_MESSAGES];
    size_t n = newest_first(order);
    if (message_shown >= n) {
        return false;
    }
    const struct link_message *x = &companion.messages[order[message_shown]];
    memset(&draft, 0, sizeof draft);
    draft.group = x->kind == LINK_KIND_GROUP;
    if (draft.group) {
        memcpy(draft.to, x->group, sizeof x->group);
    } else {
        memcpy(draft.to, x->address, TERN_ADDRESS_LEN);
    }
    with_whom(x, draft.who);
    draft.on = true;
    screen_seen(); /* someone is looking at what they reply to */
    return true;
}

/* Hands the draft to the link, as a client's SEND or SEND_GROUP would be, and on to the Messages
 * page's newest, where it now is; if the link does not take it, it stays, saying why. */
static void draft_send(void) {
    struct tern_companion_msg q = {0};
    if (draft.len == 0) {
        return;
    }
    q.type = draft.group ? TERN_C_SEND_GROUP : TERN_C_SEND;
    if (draft.group) {
        memcpy(q.group, draft.to, sizeof q.group);
    } else {
        memcpy(q.address, draft.to, TERN_ADDRESS_LEN);
    }
    q.ref = plat_random32();
    q.text_len = draft.len;
    memcpy(q.text, draft.text, draft.len);
    if (ask(&q)) {
        printf("sent from the keyboard to %s: \"%.*s\"\n", draft.who, (int)draft.len, draft.text);
        memset(&draft, 0, sizeof draft);
        message_shown = 0;
        return;
    }
    switch (board_answer.code) {
    case TERN_C_ERR_FULL:
        draft.error = "no room";
        break;
    case TERN_C_ERR_NOT_HELD:
        draft.error = "group left";
        break;
    case TERN_C_ERR_ADDRESS:
        draft.error = "bad address";
        break;
    default:
        draft.error = "not taken";
        break;
    }
}

/* The keyboard and the trackball, on a board with them. A key or a roll wakes the screen, and does
 * nothing else if it was dark. On the Messages page, typing starts a reply to the message shown,
 * and Enter a new message, first choosing whom to: rolling, or a name's first letter, chooses, and
 * Enter writes. On another page, a key shows the Messages page. While one is written, Enter sends
 * it, Backspace takes back a character, and once it is empty puts it away, as a press does.
 * Rolling up and down shows newer and older messages, or More's choices; left and right, the page
 * before and after, as a press does. */
static void poll_keys(void) {
    int dx, dy;
    board_ball(&dx, &dy);
    int c = board_key();
    if ((c == 0 && dx == 0 && dy == 0) || !have_screen) {
        return;
    }
    tern_time now = board_now();
    bool waking = screen_asleep || now < boot_until;
    screen_wake();
    screen_due = 0;
    if (waking) {
        boot_until = 0;
        return;
    }
    if (picking.on) {
        size_t k = target_count();
        if (c == BOARD_KEY_BACK) {
            picking.on = false;
        } else if (c == BOARD_KEY_ENTER && k > 0) {
            memset(&draft, 0, sizeof draft);
            if (target(picking.chosen < k ? picking.chosen : 0, draft.to, draft.who,
                       &draft.group)) {
                draft.on = true;
            }
            picking.on = false;
        } else if (c != 0 && k > 0) {
            /* A letter: the next one whose name starts with it. */
            for (size_t step = 1; step <= k; step++) {
                size_t i = (picking.chosen + step) % k;
                uint8_t to[TERN_ADDRESS_LEN];
                char who[UI_NAME + 1];
                bool group;
                if (target(i, to, who, &group) && tolower((unsigned char)who[0]) == tolower(c)) {
                    picking.chosen = (uint8_t)i;
                    break;
                }
            }
        } else if (dy != 0 && k > 0) {
            picking.chosen = (uint8_t)(((int)picking.chosen + dy % (int)k + (int)k) % (int)k);
        }
        return;
    }
    if (draft.on) {
        if (c == BOARD_KEY_ENTER) {
            draft_send();
        } else if (c == BOARD_KEY_BACK) {
            if (draft.len == 0) {
                draft.on = false;
            } else {
                draft.len--;
                draft.error = NULL;
            }
        } else if (c != 0 && draft.len < sizeof draft.text) {
            draft.text[draft.len++] = (char)c;
            draft.error = NULL;
        }
        return;
    }
    if (c == BOARD_KEY_ENTER && screen_page == UI_MESSAGES) {
        picking.on = true;
        picking.chosen = 0;
        return;
    }
    if (c != 0 && c != BOARD_KEY_BACK && c != BOARD_KEY_ENTER) {
        if (screen_page != UI_MESSAGES) {
            screen_page = UI_MESSAGES;
            menu_choice = -1;
            message_shown = 0;
            confirm_page = -1;
            screen_looked = true;
        } else if (draft_start()) {
            draft.text[draft.len++] = (char)c;
        }
        return;
    }
    if (screen_page == UI_MORE && menu_choice >= 0 && dy != 0) {
        menu_choice = (int8_t)(((menu_choice + dy) % UI_MENU + UI_MENU) % UI_MENU);
    } else if (screen_page == UI_MESSAGES && dy != 0) {
        message_shown = (uint8_t)(dy < 0 && -dy > message_shown ? 0 : message_shown + dy);
        screen_looked = true;
    } else if (dx != 0 && screen_page < UI_MAIN && !(screen_page == UI_MORE && menu_choice >= 0)) {
        screen_page = (screen_page + dx % UI_MAIN + UI_MAIN) % UI_MAIN;
        message_shown = 0;
        nearby_first = 0;
        confirm_page = -1;
        screen_looked = true;
    }
}

#endif
/* The boot screen, as far as the board knows itself yet. */
static void show_start(void) {
    if (have_screen) {
        SCENE(sc);
        ui_boot(&start_info, sc);
        present(sc);
        screen_flush();
    }
}

/* The board cannot start: why, on the screen, for someone with no console to read it. The screen
 * sleeps as it would have, so a board left like this does not run its battery down lighting it,
 * and PRG lights it again. PRG held turns it off, and an empty battery does, as when it runs.
 * Never returns. */
__attribute__((noreturn)) static void halt(enum ui_fault why, int code) {
    if (plat_update_on_trial()) {
        /* An update that cannot start: back to the firmware that could. */
        printf("this firmware, new from an update, cannot start: going back to the one before\n");
        fflush(stdout);
        plat_update_reject();
    }
    if (have_screen) {
        SCENE(sc);
        ui_fault(why, &start_info, code, sc);
        present(sc);
        screen_flush();
    }
    tern_time woken = board_now(), down = 0, battery_due = 0;
    bool was = false;
    crumb_at(plat_crumb(), CRUMB_HALTED);
    for (;;) {
        plat_watchdog_feed(); /* stopped on purpose, and saying why: not to be restarted */
        tern_time now = board_now();
        bool pressed = board_button();
        if (pressed) {
            woken = now;
            down = was ? down : now;
            unsigned s = off_seconds(now - down);
            if (s != off_shown && have_screen) {
                SCENE(sc);
                ui_turning_off(s, sc);
                present(sc);
            }
            off_shown = s;
        } else if (off_shown != 0) {
            off_shown = 0; /* let go in time */
            if (have_screen) {
                SCENE(sc);
                ui_fault(why, &start_info, code, sc);
                present(sc);
            }
        }
        was = pressed;
        if (now >= battery_due) {
            battery_due = now + (tern_time)BATTERY_S * 1000000000LL;
            battery_mv = board_battery_mv();
            power_watch(&watch, battery_mv);
            if (power_empty(&watch)) {
                turn_off(UI_OFF_EMPTY);
            }
        }
        bool want = settings.screen_sleep == 0 ||
                    now - woken < (tern_time)settings.screen_sleep * 1000000000LL;
        if (have_screen && want == screen_asleep && board_screen_power(want)) {
            screen_asleep = !want;
        }
        if (!screen_asleep) {
            screen_flush(); /* what changed, and a page the screen did not take before */
        }
        plat_sleep_ms(50);
    }
}

void node_main(void) {
    /* The watchdog first: everything after it is the node's to keep feeding it. What the loop was
     * doing when the watchdog last restarted it is kept, and said once the console is there. */
    struct crumb *const cr = plat_crumb();
    bool watchdog_said = crumb_boot(cr, plat_started_by_watchdog());
    plat_watchdog_start();

    /* Turned off for an empty battery, and woken to look at it again: off again at once, with
     * nothing lit, unless it has been charged a little. The radio is still asleep. */
    bool have_battery = board_battery_init();
    if (board_woke_by_timer()) {
        uint16_t mv = have_battery ? board_battery_mv() : 0;
        if (mv >= POWER_NONE_MV && mv < POWER_RESTART_MV) {
            board_off(EMPTY_CHECK_S);
        }
    }

    /* The screen first, so that if the board cannot start it can say why. */
    start_info.version = CONFIG_TERN_VERSION;
#if TERN_HOSTED
    /* Hosted, the screen is the application's: the node draws nothing, and does not start it. */
    have_screen = false;
#else
    have_screen = board_screen_init();
#endif
    if (have_screen) {
        display_init(&screen);
#if TERN_COLOUR
        colour = board_screen_colour(&colour_w, &colour_h) && colour_w <= PANEL_W_MAX &&
                 colour_h <= PANEL_H_MAX;
#endif
    }
    show_start();

    /* Too little left to run on: say so, and off, before anything draws more. */
    battery_mv = have_battery ? board_battery_mv() : 0;
    if (battery_mv >= POWER_NONE_MV && battery_mv < POWER_EMPTY_MV) {
        turn_off(UI_OFF_EMPTY);
    }
    power_watch(&watch, battery_mv);

    /* Erasing, if the Reset page asked, keeps the time on the air: the region's limit on
     * transmitting does not start again because the board did. */
    int code = 0;
    bool erasing = plat_erase_asked();
    switch (plat_store_start(erasing, "airtime", &code)) {
    case PLAT_STORE_OK:
        if (erasing) {
            printf("erased, as the Reset page asked: this board is new\n");
        }
        break;
    case PLAT_STORE_ERASE_FAILED:
        printf("could not erase the flash (%s). Not starting.\n", plat_error_name(code));
        halt(UI_FAULT_STORAGE, code);
    case PLAT_STORE_NEEDS_ERASE:
        /* Never erased to make room: the saved session is what stops counters repeating, and the
         * identity is the board's address. */
        printf("the storage needs erasing (%s). Not starting: this board's identity and session "
               "would be lost. Erase the flash yourself; the board will then have a new "
               "address.\n",
               plat_error_name(code));
        halt(UI_FAULT_STORAGE, 0);
    case PLAT_STORE_FAILED:
        printf("the storage did not start (%s). Not starting.\n", plat_error_name(code));
        halt(UI_FAULT_STORAGE, code);
    }
    if (!board_console_init()) {
        printf("the console did not start\n");
    }
    if (watchdog_said) {
        print_watchdog(cr);
    }

    /* The battery has been read: the platform's generator may now take what it needs to be a true
     * one (on the ESP32, the ADC's noise source), before the identity and the router's seed are
     * made below. */
    plat_entropy_start();

#if CONFIG_TERN_REGION_EU868
    region = tern_region(TERN_REGION_EU868);
#elif CONFIG_TERN_REGION_AU915
    region = tern_region(TERN_REGION_AU915);
#elif CONFIG_TERN_REGION_NZ915
    region = tern_region(TERN_REGION_NZ915);
#elif CONFIG_TERN_REGION_CL915
    region = tern_region(TERN_REGION_CL915);
#elif CONFIG_TERN_REGION_MY919
    region = tern_region(TERN_REGION_MY919);
#elif CONFIG_TERN_REGION_TH920
    region = tern_region(TERN_REGION_TH920);
#elif CONFIG_TERN_REGION_RU868
    region = tern_region(TERN_REGION_RU868);
#elif CONFIG_TERN_REGION_KZ863
    region = tern_region(TERN_REGION_KZ863);
#else
    region = tern_region(TERN_REGION_US915);
#endif
    int8_t power = build_power(region);
    /* What a client set, over what the build chose. Each was checked against the region and the
     * antenna when it was set; if the pair no longer fits, the build's settings are used. */
    struct settings saved;
    saved.screen_sleep = CONFIG_TERN_SCREEN_SLEEP_S;
    saved.screen_flags = SCREEN_FLAGS;
    saved.cards = 0;
    saved.card_name_len = 0;
    saved.receiver_off = 0;
    saved.sleep = 0;
    saved.locked = 0;
    if ((store_load(NULL, "settings", &saved, sizeof saved) ||
         store_load(NULL, "settings", &saved, offsetof(struct settings, locked)) ||
         store_load(NULL, "settings", &saved, offsetof(struct settings, sleep)) ||
         store_load(NULL, "settings", &saved, offsetof(struct settings, receiver_off)) ||
         store_load(NULL, "settings", &saved, offsetof(struct settings, cards)) ||
         store_load(NULL, "settings", &saved, offsetof(struct settings, screen_flags)) ||
         store_load(NULL, "settings", &saved, offsetof(struct settings, screen_sleep))) &&
        saved.magic == SETTINGS_MAGIC) {
        settings = saved;
    }
    const struct tern_region *chosen =
        settings.region != 0 ? tern_region((enum tern_region_id)settings.region) : NULL;
    if (chosen == NULL) {
        chosen = region;
    }
    int8_t chosen_power = settings_power(chosen);
    /* A power a client saved that the region's limits, as this build has them, no longer allow:
     * moved inside them, keeping the region, rather than dropped with it. What was saved is
     * kept, so it holds again if the limits come back. */
    if (settings.power != POWER_UNSET && !power_follows_region()) {
        int8_t fit =
            tern_region_nearest_dbm(chosen, chosen_power, TX_MIN_DBM, CONFIG_TERN_ANTENNA_DBI);
        if (fit != chosen_power) {
            printf("the power a client saved, %d dBm, is not one %s allows into this antenna: "
                   "sending at %d dBm\n",
                   chosen_power, chosen->name, fit);
            chosen_power = fit;
        }
    }
    if (board_power_ok(chosen_power) &&
        tern_region_radio(chosen, chosen_power, CONFIG_TERN_ANTENNA_DBI, &cfg) == TERN_OK) {
        region = chosen;
        power = chosen_power;
    } else {
        printf("the settings a client saved do not fit this antenna; using the build's\n");
    }
    if (!board_power_ok(power)) {
        printf("%d dBm is not a power the %s gives (%d to %d dBm). Not starting.\n", power,
               board_title(), board_power_min(), board_power_max());
        halt(UI_FAULT_POWER, 0);
    }
    if (tern_region_radio(region, power, CONFIG_TERN_ANTENNA_DBI, &cfg) != TERN_OK) {
        if (region->min_eirp_dbm != TERN_POWER_NO_FLOOR) {
            printf("%d dBm into a %d dBi antenna is not a power %s allows (%d to %d dBm "
                   "radiated). Not starting.\n",
                   power, CONFIG_TERN_ANTENNA_DBI, region->name, region->min_eirp_dbm,
                   region->max_eirp_dbm);
        } else {
            printf("%d dBm into a %d dBi antenna is more than %s allows (%d dBm radiated). Not "
                   "starting.\n",
                   power, CONFIG_TERN_ANTENNA_DBI, region->name, region->max_eirp_dbm);
        }
        halt(UI_FAULT_POWER, 0);
    }
    /* Experiments: a build may move the board off its region's profile. The region's limit on
     * transmitting still applies. */
    if (CONFIG_TERN_FREQ_HZ != 0) {
        cfg.freq_hz = CONFIG_TERN_FREQ_HZ;
    }
    if (CONFIG_TERN_SF != 0) {
        cfg.mod.sf = CONFIG_TERN_SF;
    }
    if (CONFIG_TERN_BW_HZ != 0) {
        cfg.mod.bw_hz = CONFIG_TERN_BW_HZ;
    }
    cfg.sync_word = CONFIG_TERN_SYNC_WORD;
    off_profile = cfg.freq_hz != region->freq_hz || cfg.mod.sf != region->sf ||
                  cfg.mod.bw_hz != region->bw_hz || cfg.sync_word != TERN_SYNC_WORD;
    start_info.region = region->name;
    show_start();
    /* The board's clock starts again at a restart, so the times of what it sent before are
     * lost. All of it is counted as sent now, which can only hold the board back longer. */
    tern_duty_init(&duty, region->duty_ppm, region->duty_window_s);
    tern_time before = 0;
    if (store_load(NULL, "airtime", &before, sizeof before)) {
        tern_duty_charge(&duty, board_now(), before);
    }

    struct demo_store store = {
        .ctx = NULL, .load = store_load, .save = store_save, .random = board_random};
    had_identity = plat_store_has("identity");
    if (!demo_start(&demo, demo_slots_room(&demo_slots), &store, DEMO_HOLD)) {
        printf("could not make this board's identity and save it to flash. Not starting.\n");
        halt(UI_FAULT_IDENTITY, 0);
    }
    start_info.address = demo.id.address;
    start_info.new_address = !had_identity;
    show_start();

    /* Routing: its id from its routing key, the last sequence number used if one was kept, and
     * announces no louder than the build's power. */
#ifdef CONFIG_TERN_RELAY
    bool relay = true;
#else
    bool relay = false;
#endif
    if (settings.role <= 1) {
        relay = settings.role == 1;
    }
    /* Power control goes no lower than the region allows: on TH920, 17 dBm radiated. */
    struct tern_route_config rc = tern_route_defaults(
        &cfg.mod, cfg.tx_power_dbm,
        tern_region_lowest_dbm(region, TX_MIN_DBM, CONFIG_TERN_ANTENNA_DBI), relay);
    /* A leaf that sleeps, as it was set to. A relay never does: the router ignores it. */
    doze_setting_read(settings.sleep, &rc.sleep_wake, &rc.sleep_listen_s);
    uint64_t seed;
    if (!board_random(NULL, (uint8_t *)&seed, sizeof seed)) {
        printf("no random numbers. Not starting.\n");
        halt(UI_FAULT_RANDOM, 0);
    }
    (void)store_load(NULL, "seq", &route_seq_saved, sizeof route_seq_saved);
#ifdef CONFIG_TERN_DESTINATIONS_HEAP
    /* As many as the heap has room for and still leaves HEAP_KEPT, halving down to the static
     * table's size. */
    for (size_t n = DESTINATIONS; n > DESTINATIONS_LEAST; n /= 2) {
        struct tern_route_dest *d = calloc(n, sizeof *d);
        if (d != NULL && plat_heap_free() >= HEAP_KEPT) {
            destinations = d;
            destinations_n = n;
            break;
        }
        free(d);
    }
#endif
    tern_route_init(&route, &rc, tern_route_key_id(demo.id.key), neighbours, NEIGHBOURS,
                    destinations, destinations_n, route_seq_saved, seed, board_now());
    {
        /* The first number is the one stored ahead last time, or any with none stored. Nothing is
         * kept beyond it yet, so the first announce waits for poll_route() to store more: a board
         * that restarts again before it sends anything has used up no numbers. */
        uint16_t first = (uint16_t)seed;
        (void)store_load(NULL, "number", &first, sizeof first);
        tern_route_numbering_from(&route, first, first);
    }
    tern_route_auth(&route, &(struct tern_route_auth){.key = demo.id.key,
                                                      .ctx = &demo.id,
                                                      .sign = route_sign,
                                                      .verify = route_verify});
    power_now = cfg.tx_power_dbm;
    struct tern_forward_config fc = tern_forward_defaults();
    tern_forward_init(&forward, &fc, &route, forward_slots, FORWARD_SLOTS, seed ^ 0x666f7277u);
    struct tern_flood_config flc = tern_flood_defaults();
    tern_flood_init(&flood, &flc, &route, flood_slots, FLOOD_SLOTS, flood_seen, TERN_FLOOD_SEEN,
                    seed ^ 0x666c6f6fu, board_now());
    /* The airtime budget, which both keep to, starts full, as it does at every restart: it has
     * nothing to keep across one. The region's account, which has, is kept apart. */
    struct tern_airtime_config ac = tern_airtime_defaults();
    tern_airtime_init(&budget, &ac, &cfg.mod, relay, board_now());
    tern_forward_budget(&forward, &budget);
    tern_flood_budget(&flood, &budget);
    /* A relay keeps the sleeping leaves that name it (draft/sleeping.md): their frames are held
     * here while they sleep, and its answers to their polls paid for as acknowledgements are. */
    tern_route_budget(&route, &budget);
    if (relay) {
        struct tern_forward_kept *kept = NULL;
#if defined(__ZEPHYR__)
        kept = keeper_store;
#else
        /* From the heap, so that a chip whose static RAM is full builds as before, and only if it
         * leaves what Bluetooth and the rest need. */
        if (plat_heap_free() >= KEEPER_FRAMES * sizeof *kept + 64u * 1024u) {
            kept = calloc(KEEPER_FRAMES, sizeof *kept);
        }
#endif
        if (kept != NULL) {
            tern_forward_keeper(&forward, kept, KEEPER_FRAMES);
        } else {
            printf("no room to keep sleeping leaves: frames for one go to it as to any leaf\n");
        }
    }
    doze_init(&doze, board_now());
    wakes_load();
    keeps_load();

    int err = board_init();
    radio = board_radio();
    if (err == TERN_OK) {
        err = tern_radio_configure(&radio, &cfg);
    }
    if (err == TERN_OK) {
        err = tern_radio_receive(&radio);
    }
    if (err != TERN_OK) {
        printf("the radio did not start (error %d)\n", err);
        halt(UI_FAULT_RADIO, err);
    }

    struct link_host host = {
        .ctx = NULL,
        .firmware = FIRMWARE,
        .out = link_out,
        .view = link_view,
        .set = link_set,
        .set_time = link_set_time,
        .session = link_session,
        .wake = link_wake,
        .why = link_why,
        .end_session = link_end_session,
        .load = link_load,
        .save = link_save,
        .load_groups = link_load_groups,
        .save_groups = link_save_groups,
        .random = board_random,
        .load_ids = link_load_ids,
        .save_ids = link_save_ids,
        .load_count = link_load_count,
        .save_count = link_save_count,
        .load_writers = link_load_writers,
        .save_writers = link_save_writers,
        .load_forgotten = link_load_forgotten,
        .save_forgotten = link_save_forgotten,
        .load_card = link_load_card,
        .save_card = link_save_card,
        .load_message = link_load_message,
        .save_message = link_save_message,
        .load_state = link_load_state,
        .save_state = link_save_state,
        .update_begin = link_update_begin,
        .update_write = link_update_write,
        .update_run = link_update_run,
        .off = link_off,
        .bootloader = link_bootloader,
        .wipe = link_wipe,
        .restart = link_restart,
        .trace = link_trace,
        .look = link_look,
        .says = link_says,
        .load_owners = link_load_owners,
        .save_owners = link_save_owners,
        /* Signed by the publisher's release keys (release_keys.h), unless built for a bench. */
        .release_keys = node_release_keys,
        .n_release_keys = sizeof node_release_keys / sizeof node_release_keys[0] - 1,
#if defined(CONFIG_TERN_UPDATE_UNSIGNED)
        .take_unsigned = true,
#endif
    };
    host.updates = plat_update_how();
    printf("%s\n", host.updates == TERN_C_UPDATES_LINK
                       ? "a client can update this board over the link"
                   : host.updates == TERN_C_UPDATES_BOOTLOADER
                       ? "a client can update this board by its bootloader, over Bluetooth"
                       : "this board is updated over USB: its bootloader takes no update a client "
                         "can count on");
    if (host.updates != TERN_C_UPDATES_NONE) {
        host.board = BOARD;
        host.update_room = plat_update_room();
    }
    host.release = CONFIG_TERN_VERSION;
    link_init(&companion, &host);
    if (store_load(NULL, "trial", &trial, sizeof trial) && trial.on) {
        trial_end = board_now() + TERN_MANAGE_TRIAL;
        printf("a setting an owner changed over the mesh is on trial: it goes back in %u s unless "
               "an owner is heard from\n",
               (unsigned)(TERN_MANAGE_TRIAL / TERN_S(1)));
    } else {
        trial.on = 0;
    }
    if (plat_update_on_trial()) {
        /* On the air and listening: an image that gets this far is one to keep. */
        plat_update_confirm();
        printf("this firmware, new from an update, started: it is kept\n");
    }
    demo_trust(&demo, link_trusted, NULL);
    /* The name given in first contact is the card name, whether or not cards are on: its length
     * and then its bytes, as settings keeps them. */
    _Static_assert(offsetof(struct settings, card_name) ==
                       offsetof(struct settings, card_name_len) + 1,
                   "the card name follows its length");
    demo_name(&demo, &settings.card_name_len);
    receiver_power(!settings.receiver_off);
    link_open(&companion, LINK_SERIAL, LINK_LAPSE, 0);
    /* The board's own connection, for what is typed at its console. */
    link_open(&companion, LINK_BOARD, 0, 0);
    ask(&(struct tern_companion_msg){.type = TERN_C_HELLO, .version = TERN_COMPANION_VERSION});
    tern_companion_parser_init(&parser);

    if (!have_battery) {
        printf("the battery's ADC did not start: the battery is reported as unknown\n");
    }
    const char *key = board_button_name();
    if (have_screen && key != NULL) {
        printf("\nTern demo on the %s. Type 'status'. %s shows the screen's next page; "
               "'screen bench on' adds the bench pages.\n",
               board_title(), key);
    } else if (have_screen) {
        printf("\nTern demo on the %s. Type 'status'.\n", board_title());
    } else if (key != NULL) {
        printf("\nTern demo on the %s, with no screen found. Type 'status', or press %s "
               "to ping.\n",
               board_title(), key);
    } else {
        printf("\nTern demo on the %s, with no screen found. Type 'status'.\n", board_title());
    }
    /* A line a log of the console can be split at: each start, and what started. */
    printf("=== started: %s, routing id %08lx, a %s ===\n", FIRMWARE, (unsigned long)route.id,
           route.config.relay ? "relay" : "leaf");
    pairing_passkey = PAIRING_NONE;
    start_bluetooth();
    status();
    boot_until = board_now() + (tern_time)BOOT_MS * 1000000;
    screen_wake();
    for (;;) {
        /* Fed once a pass: a step that never returns restarts the board, and the step it was in is
         * kept (crumb.h). */
        plat_watchdog_feed();
        crumb_pass(cr);
        crumb_at(cr, CRUMB_RADIO);
        poll_doze();
        if (!doze.dozing) {
            poll_radio();
        }
        poll_watch();
        poll_keeps();
        poll_trial();
        if (bench) {
            crumb_at(cr, CRUMB_BEACON);
            poll_beacon();
        } else {
            crumb_at(cr, CRUMB_CONTACT);
            poll_contact();
            crumb_at(cr, CRUMB_OUTGOING);
            poll_outgoing();
            poll_sleep_tell();
            crumb_at(cr, CRUMB_FORWARD);
            /* What sends waits while the radio sleeps: poll_doze() wakes it first. */
            if (!doze.dozing) {
                poll_forward();
            }
            crumb_at(cr, CRUMB_CARD);
            poll_card();
            if (!doze.dozing) {
                poll_ask();
            }
            crumb_at(cr, CRUMB_FLOOD);
            if (!doze.dozing) {
                poll_flood();
            }
            crumb_at(cr, CRUMB_ROUTE);
            if (!doze.dozing) {
                poll_route();
            }
            crumb_at(cr, CRUMB_WRITERS);
            poll_writers();
        }
        crumb_at(cr, CRUMB_CONSOLE);
        poll_console();
        crumb_at(cr, CRUMB_BLE);
        poll_ble();
#if TERN_LINK_APP
        poll_app();
#endif
        crumb_at(cr, CRUMB_BUTTON);
        poll_button();
#if TERN_KEYBOARD
        poll_keys();
#endif
        crumb_at(cr, CRUMB_SCREEN);
        poll_screen();
        crumb_at(cr, CRUMB_BATTERY);
        poll_battery();
        crumb_at(cr, CRUMB_RECEIVER);
        poll_receiver();
        crumb_at(cr, CRUMB_RESTART);
        restart_if_due();
        crumb_at(cr, CRUMB_TX_CHECK);
        if (transmitting && board_now() > tx_deadline) {
            /* TX_DONE never came. Listen again rather than stay busy for ever. */
            printf("the radio never said the frame had gone; listening again\n");
            transmitting = false;
            if (forward_out) {
                /* Counted as gone: the forwarder listens for it, and sends it again unheard. */
                tern_forward_sent(&forward, board_now(), forward_handle);
                forward_out = false;
            }
            if (route_out) {
                /* Counted as gone, as the router has already counted it; but not as on the air,
                 * so that numbers are still stored ahead one at a time. */
                tern_route_sent(&route, board_now());
                route_out = false;
            }
            if (flood_out) {
                /* Not known to have gone: a frame of this board's goes back to wait its turn,
                 * and its message stays waiting; one being passed on is let go. */
                tern_flood_withdrawn(&flood, board_now(), flood_handle);
                flood_out = false;
                flood_own = -1;
            }
            tern_radio_receive(&radio);
        }
        crumb_at(cr, CRUMB_YIELD);
        poll_led();
        if (doze.dozing) {
            /* The radio asleep, the loop turns less often: the console, the button and Bluetooth
             * are looked at each turn still, and the radio is woken in time (poll_doze()). */
            plat_sleep_ms(doze_slice_ms(&doze, board_now()));
        } else {
            plat_yield();
        }
    }
}
