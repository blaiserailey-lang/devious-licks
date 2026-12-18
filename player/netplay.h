/*
 * Online play for the Devious Licks Player: two copies of the same game, one
 * on each Mac, kept in step by trading only the controller presses.
 *
 * How it works (delay-based lockstep):
 *   - Both players start the game from power-on with the same game file, the
 *     same emulator settings and the same battery save (the host sends its
 *     own). The N64 emulator is deterministic, so the same presses on the same
 *     frames give the same game on both Macs.
 *   - What a player presses on frame F is used on frame F + delay on both
 *     Macs. The delay (2 to 8 frames) is picked from the measured round trip,
 *     so the presses normally arrive before they are needed. When they don't,
 *     the game waits for them instead of guessing.
 *   - Every two seconds both sides fingerprint the console's memory. If the
 *     two ever differ (a bug, or two kinds of Mac doing a sum differently),
 *     the host sends its whole game state and the guest takes it over.
 *
 * The two Macs talk to each other directly over UDP. Each learns its public
 * address from a STUN server, the library app trades the addresses through
 * the Devious Licks room-code service, and both then send to each other at
 * the same time so their routers let the traffic through ("hole punching").
 *
 * The library app talks to the player through two pipes:
 *   player -> app: one JSON object per line on file descriptor 3
 *                  (candidates, status, connected, error, ended)
 *   app -> player: text lines on stdin: "peer <ip:port> <ip:port>..." and "cancel"
 */
#ifndef DL_NETPLAY_H
#define DL_NETPLAY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* One player's controller on one frame. */
typedef struct {
  uint16_t buttons;  /* libretro joypad ids, bit n = id n */
  int16_t axis[4];   /* left x, left y, right x, right y */
} np_input;

enum np_role { NP_HOST = 0, NP_GUEST = 1 };

typedef struct {
  enum np_role role;
  uint8_t session[8];   /* from the room: packets without it are dropped */
  uint64_t rom_hash;    /* both sides must play the very same file */
  uint64_t options_hash;/* ...with the very same emulator settings */
  int local_test;       /* also offer 127.0.0.1 (two players on one machine, tests) */
  int no_stun;          /* skip STUN (tests) */
  int fixed_delay;      /* 0 = pick from the round trip */
  int check_every;      /* frames between memory fingerprints (0 = every 2 seconds) */
} np_config;

/* Called while waiting, so the game window keeps answering. Returns false
 * when the player wants to stop (window closed, Esc). */
typedef bool (*np_idle_fn)(void);

/* What np_wait_frame found. */
enum np_wait { NP_READY = 0, NP_RESYNC_INCOMING = 1, NP_STOP = 2, NP_LOST = 3 };

/* Opens the socket and reports this side's addresses to the app. 0 = fine. */
int np_setup(const np_config *cfg);
/* Waits for the friend's addresses from the app, reaches them and checks the
 * two sides match. 0 = connected; otherwise np_error() says why. */
int np_connect(np_idle_fn idle);
/* Host: sends the battery save and the delay; guest: receives them into
 * sram (sram_size bytes; anything the host sends beyond that is dropped). */
int np_start(void *sram, size_t sram_size, np_idle_fn idle);

int np_delay(void);
double np_rtt_ms(void);
const char *np_error(void);
/* "lost" (the friend vanished), "left" (the friend quit), "mismatch",
 * "unreachable", "cancelled"... for the app to word its message. */
const char *np_error_code(void);

/* This side's controller for frame f (called once per frame, in order, for
 * the frames the delay puts ahead). */
void np_set_local(long frame, const np_input *in);
long np_local_through(void);
/* Waits until both players' presses for frame f are known. */
enum np_wait np_wait_frame(long frame, np_idle_fn idle);
/* Both players' presses for frame f (valid for recent frames). */
void np_inputs(long frame, np_input out[2]);
/* After frame f ran: fingerprints the memory every so often. Returns true
 * on the host when the guest's game has drifted and needs the host's state. */
bool np_frame_done(long frame, const void *ram, size_t ram_size);

/* Host: sends its state as it is after `frame` and waits until the guest has
 * taken it over. */
int np_resync_send(long frame, const void *state, size_t size, np_idle_fn idle);
/* Guest: receives the host's state. *frame = the frame it belongs to. The
 * buffer stays owned by the netplay code until np_resync_done(). */
int np_resync_receive(long *frame, const void **state, size_t *size, np_idle_fn idle);
void np_resync_done(void);

/* Keeps answering for a while (so the friend gets this side's last presses). */
void np_linger(int ms);
/* Tells the friend this side is leaving. */
void np_bye(void);
/* A line of JSON to the app (fd 3, or nowhere). */
void np_report(const char *type, const char *fmt, ...);

/* Counters for the log. */
void np_stats(char *buf, size_t len);

#endif
