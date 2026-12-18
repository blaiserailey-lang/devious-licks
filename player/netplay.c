/*
 * Online play for the Devious Licks Player. See netplay.h for how it works.
 *
 * Packets (UDP, little-endian), all starting with
 *   "DLN1" | type (1 byte) | session (8 bytes)
 * and then, by type:
 *   HELLO, HELLO_ACK  role, protocol, game file hash (8), settings hash (8)
 *   PING, PONG        a time stamp (8), echoed
 *   START             (host) the delay, the battery save's size (4)
 *   READY             (guest) the battery save arrived: the game starts
 *   INPUT             ack (4), epoch (1), checkpoint frame (4) + hash (8),
 *                     first frame (4), count (1), count x 10 bytes of presses
 *   BLOB, BLOB_ACK    a file in pieces (the battery save, a game state):
 *                     id (4), total (4), offset (4), piece; the ack carries
 *                     id (4) and how much has arrived in order (4)
 *   RESYNC            (host) id (4), frame (4), raw size (4): the state of
 *                     that frame comes as blob id
 *   RESYNC_DONE       (guest) id (4)
 *   BYE               the other side is leaving
 */
#include "netplay.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

enum { T_HELLO = 1, T_HELLO_ACK, T_PING, T_PONG, T_START, T_READY, T_INPUT, T_BLOB, T_BLOB_ACK, T_RESYNC, T_RESYNC_DONE, T_BYE };
#define PROTOCOL 1
#define HDR 13
#define MAX_PACKET 1400
#define CHUNK 1150             /* blob bytes per packet: well under any path's limit */
#define WINDOW 256             /* blob pieces in flight */
#define RING 1024              /* frames of presses kept */
#define MAX_SEND_FRAMES 60     /* presses per INPUT packet */
#define CHECK_EVERY 120        /* frames between memory fingerprints (2 s), unless the config says otherwise */
#define LOST_AFTER_MS 15000.0  /* nothing heard for this long during the game: the friend is gone */
#define PUNCH_FOR_MS 30000.0   /* how long to try to reach the friend */
#define SRAM_BLOB 1
#define STATE_BLOB 100

static np_config cfg;
static int sock = -1;
static int ctrl_fd = -1;
static unsigned short local_port;

static char err_text[300];
static char err_code[32];

/* The friend: every address the app gave us, and the one that answered. */
static struct sockaddr_in cands[16];
static int n_cands;
static bool have_peer_list, cancelled;
static struct sockaddr_in peer;
static bool have_peer, got_hello, got_ack, peer_left;
static double last_heard;
static double rtt = -1;
static int delay = 3;

/* START / READY */
static bool start_seen, ready_seen;
static uint32_t start_sram_total;

/* presses */
static np_input local_in[RING], remote_in[RING];
static long local_have;   /* this side's presses are known through this frame */
static long remote_have;  /* the friend's presses have arrived in order through this frame */
static long remote_acked; /* the friend has this side's presses through this frame */

/* memory fingerprints */
static uint8_t epoch;                 /* goes up with every resync, on both sides */
static long my_ck_frame;              /* this side's newest fingerprint */
static uint64_t my_ck_hash;
static struct { long frame; uint64_t hash; } host_cks[16]; /* the host keeps its last few */
static long peer_ck_frame;            /* the friend's newest, of this epoch */
static uint64_t peer_ck_hash;
static long checked_through;          /* host: compared up to here */
static long last_resync_frame = -1;
static unsigned long n_checks, n_resyncs, n_stalls, n_sent, n_received;

/* resync */
static uint32_t resync_id;            /* host: the one being sent; guest: the one being received */
static long resync_frame;
static uint32_t resync_raw;
static bool resync_pending, resync_done_seen;
static uint32_t resync_finished_id;   /* guest: the last one taken over */

/* a file in pieces, one each way */
static struct {
  uint32_t id, total, base, next;
  const uint8_t *data;
  double progress;
  bool acked;
} out_blob;
static struct {
  uint32_t id, total, have;
  uint8_t *data;
  bool complete;
} in_blob;

static double now_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

/* ---------- reporting to the app ---------- */
void np_report(const char *type, const char *fmt, ...) {
  char body[1500] = "";
  if (fmt) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(body, sizeof body, fmt, ap);
    va_end(ap);
  }
  char line[1700];
  int n = snprintf(line, sizeof line, "{\"type\":\"%s\"%s%s}\n", type, body[0] ? "," : "", body);
  if (n > 0 && ctrl_fd >= 0 && write(ctrl_fd, line, (size_t)(n < (int)sizeof line ? n : (int)sizeof line - 1)) < 0) { /* the app is gone: nothing to do */ }
  fprintf(stderr, "[net] %s", line);
}

/* JSON string contents: the messages are our own, but keep them well-formed. */
static void json_text(char *out, size_t len, const char *in) {
  size_t j = 0;
  for (; *in && j + 7 < len; in++) {
    unsigned char c = (unsigned char)*in;
    if (c == '"' || c == '\\') { out[j++] = '\\'; out[j++] = (char)c; }
    else if (c < 0x20) j += (size_t)snprintf(out + j, len - j, "\\u%04x", c);
    else out[j++] = (char)c;
  }
  out[j] = 0;
}

static int fail(const char *code, const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(err_text, sizeof err_text, fmt, ap);
  va_end(ap);
  snprintf(err_code, sizeof err_code, "%s", code);
  char safe[700];
  json_text(safe, sizeof safe, err_text);
  np_report("error", "\"code\":\"%s\",\"message\":\"%s\"", code, safe);
  return -1;
}

const char *np_error(void) { return err_text; }
const char *np_error_code(void) { return err_code; }
int np_delay(void) { return delay; }
double np_rtt_ms(void) { return rtt; }

/* ---------- bytes ---------- */
static void put16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static void put64(uint8_t *p, uint64_t v) { for (int i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static uint16_t get16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t get32(const uint8_t *p) { uint32_t v = 0; for (int i = 3; i >= 0; i--) v = (v << 8) | p[i]; return v; }
static uint64_t get64(const uint8_t *p) { uint64_t v = 0; for (int i = 7; i >= 0; i--) v = (v << 8) | p[i]; return v; }

static size_t header(uint8_t *p, int type) {
  memcpy(p, "DLN1", 4);
  p[4] = (uint8_t)type;
  memcpy(p + 5, cfg.session, 8);
  return HDR;
}

static void send_to(const struct sockaddr_in *to, const uint8_t *p, size_t len) {
  if (sendto(sock, p, len, 0, (const struct sockaddr *)to, sizeof *to) >= 0) n_sent++;
}

static void send_peer(const uint8_t *p, size_t len) {
  if (have_peer) send_to(&peer, p, len);
}

static const char *addr_text(const struct sockaddr_in *a) {
  static char buf[4][32];
  static int slot;
  slot = (slot + 1) % 4;
  char ip[INET_ADDRSTRLEN] = "?";
  inet_ntop(AF_INET, &a->sin_addr, ip, sizeof ip);
  snprintf(buf[slot], sizeof buf[slot], "%s:%u", ip, ntohs(a->sin_port));
  return buf[slot];
}

static bool same_addr(const struct sockaddr_in *a, const struct sockaddr_in *b) {
  return a->sin_addr.s_addr == b->sin_addr.s_addr && a->sin_port == b->sin_port;
}

/* ---------- setting up: the socket and this side's addresses ---------- */
static bool parse_addr(const char *text, struct sockaddr_in *out) {
  char ip[64];
  const char *colon = strrchr(text, ':');
  if (!colon || colon == text || (size_t)(colon - text) >= sizeof ip) return false;
  memcpy(ip, text, (size_t)(colon - text));
  ip[colon - text] = 0;
  long port = strtol(colon + 1, NULL, 10);
  if (port <= 0 || port > 65535) return false;
  memset(out, 0, sizeof *out);
  out->sin_family = AF_INET;
  out->sin_port = htons((unsigned short)port);
  return inet_pton(AF_INET, ip, &out->sin_addr) == 1;
}

/* Asks STUN servers which public address and port the world sees this
 * socket as. Returns how many distinct answers were written to out. */
static int stun(struct sockaddr_in *out, int max) {
  static const char *const servers[][2] = { { "stun.l.google.com", "19302" }, { "stun.cloudflare.com", "3478" }, { "stun1.l.google.com", "19302" } };
  struct sockaddr_in to[3];
  int n_to = 0, found = 0;
  for (size_t i = 0; i < sizeof servers / sizeof servers[0]; i++) {
    struct addrinfo hints = { 0 }, *res = NULL;
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    if (getaddrinfo(servers[i][0], servers[i][1], &hints, &res) == 0 && res) {
      memcpy(&to[n_to++], res->ai_addr, sizeof to[0]);
      freeaddrinfo(res);
    }
  }
  if (!n_to) return 0;
  uint8_t req[20], txid[12];
  for (int i = 0; i < 12; i++) txid[i] = (uint8_t)(rand() & 255);
  req[0] = 0; req[1] = 1; req[2] = 0; req[3] = 0; /* Binding Request, no attributes */
  req[4] = 0x21; req[5] = 0x12; req[6] = 0xA4; req[7] = 0x42;
  memcpy(req + 8, txid, 12);
  double until = now_ms() + 1500, next_send = 0;
  int answers = 0;
  while (now_ms() < until && answers < n_to) {
    if (now_ms() >= next_send) {
      for (int i = 0; i < n_to; i++) sendto(sock, req, sizeof req, 0, (struct sockaddr *)&to[i], sizeof to[i]);
      next_send = now_ms() + 400;
    }
    struct pollfd pfd = { sock, POLLIN, 0 };
    if (poll(&pfd, 1, 50) <= 0) continue;
    uint8_t buf[600];
    struct sockaddr_in from;
    socklen_t fl = sizeof from;
    ssize_t n;
    while ((n = recvfrom(sock, buf, sizeof buf, 0, (struct sockaddr *)&from, &fl)) > 0) {
      fl = sizeof from;
      if (n < 20 || buf[0] != 0x01 || buf[1] != 0x01 || memcmp(buf + 8, txid, 12) || get32(buf + 4) != 0x42A41221u) continue;
      answers++;
      size_t len = (size_t)((buf[2] << 8) | buf[3]), at = 20;
      while (at + 4 <= 20 + len && at + 4 <= (size_t)n) {
        unsigned type = (unsigned)((buf[at] << 8) | buf[at + 1]), alen = (unsigned)((buf[at + 2] << 8) | buf[at + 3]);
        if (at + 4 + alen > (size_t)n) break;
        const uint8_t *v = buf + at + 4;
        if ((type == 0x0020 || type == 0x0001) && alen >= 8 && v[1] == 0x01) { /* (XOR-)MAPPED-ADDRESS, IPv4 */
          struct sockaddr_in a = { 0 };
          a.sin_family = AF_INET;
          uint16_t port = (uint16_t)((v[2] << 8) | v[3]);
          uint32_t ip = ((uint32_t)v[4] << 24) | ((uint32_t)v[5] << 16) | ((uint32_t)v[6] << 8) | v[7];
          if (type == 0x0020) { port ^= 0x2112; ip ^= 0x2112A442u; }
          a.sin_port = htons(port);
          a.sin_addr.s_addr = htonl(ip);
          bool dup = false;
          for (int k = 0; k < found; k++) dup |= same_addr(&out[k], &a);
          if (!dup && found < max) out[found++] = a;
          if (type == 0x0020) break;
        }
        at += 4 + ((alen + 3) & ~3u);
      }
    }
  }
  return found;
}

int np_setup(const np_config *c) {
  cfg = *c;
  if (cfg.check_every <= 0) cfg.check_every = CHECK_EVERY;
  struct stat st;
  ctrl_fd = fstat(3, &st) == 0 ? 3 : -1;
  srand((unsigned)(now_ms() * 1000.0) ^ (unsigned)getpid());
  fcntl(0, F_SETFL, fcntl(0, F_GETFL) | O_NONBLOCK);
  sock = socket(AF_INET, SOCK_DGRAM, 0);
  if (sock < 0) return fail("socket", "Could not open a network connection (%s).", strerror(errno));
  int big = 4 << 20;
  setsockopt(sock, SOL_SOCKET, SO_RCVBUF, &big, sizeof big);
  setsockopt(sock, SOL_SOCKET, SO_SNDBUF, &big, sizeof big);
  struct sockaddr_in any = { 0 };
  any.sin_family = AF_INET;
  any.sin_addr.s_addr = htonl(INADDR_ANY);
  if (bind(sock, (struct sockaddr *)&any, sizeof any) < 0) return fail("socket", "Could not open a network connection (%s).", strerror(errno));
  socklen_t len = sizeof any;
  getsockname(sock, (struct sockaddr *)&any, &len);
  local_port = ntohs(any.sin_port);
  fcntl(sock, F_SETFL, fcntl(sock, F_GETFL) | O_NONBLOCK);

  char list[1200] = "";
  size_t at = 0;
  int n = 0;
  struct sockaddr_in pub[4];
  int n_pub = cfg.no_stun ? 0 : stun(pub, 4);
  for (int i = 0; i < n_pub; i++, n++) at += (size_t)snprintf(list + at, sizeof list - at, "%s\"%s\"", n ? "," : "", addr_text(&pub[i]));
  struct ifaddrs *ifs = NULL;
  if (getifaddrs(&ifs) == 0) {
    for (struct ifaddrs *i = ifs; i && at < sizeof list - 40; i = i->ifa_next) {
      if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET || !(i->ifa_flags & IFF_UP) || (i->ifa_flags & IFF_LOOPBACK)) continue;
      struct sockaddr_in a = *(struct sockaddr_in *)i->ifa_addr;
      a.sin_port = htons(local_port);
      at += (size_t)snprintf(list + at, sizeof list - at, "%s\"%s\"", n++ ? "," : "", addr_text(&a));
    }
    freeifaddrs(ifs);
  }
  if (cfg.local_test) at += (size_t)snprintf(list + at, sizeof list - at, "%s\"127.0.0.1:%u\"", n++ ? "," : "", local_port);
  if (!n) return fail("offline", "This Mac doesn't seem to be connected to a network.");
  np_report("candidates", "\"port\":%u,\"public\":%s,\"candidates\":[%s]", local_port, n_pub ? "true" : "false", list);
  return 0;
}

/* ---------- lines from the app ---------- */
static void read_app(void) {
  static char line[2048];
  static size_t used;
  for (;;) {
    if (used == sizeof line - 1) used = 0; /* an absurd line: drop it */
    ssize_t n = read(0, line + used, sizeof line - 1 - used);
    if (n == 0) { cancelled = true; return; } /* the app is gone */
    if (n < 0) return;
    used += (size_t)n;
    line[used] = 0;
    char *nl;
    while ((nl = strchr(line, '\n'))) {
      *nl = 0;
      if (!strncmp(line, "peer ", 5)) {
        char *save = NULL;
        for (char *tok = strtok_r(line + 5, " ", &save); tok && n_cands < 16; tok = strtok_r(NULL, " ", &save)) {
          struct sockaddr_in a;
          if (parse_addr(tok, &a)) cands[n_cands++] = a;
        }
        have_peer_list = true;
        fprintf(stderr, "[net] the friend can be reached at %d address%s\n", n_cands, n_cands == 1 ? "" : "es");
      } else if (!strcmp(line, "cancel")) cancelled = true;
      size_t rest = used - (size_t)(nl + 1 - line);
      memmove(line, nl + 1, rest + 1);
      used = rest;
    }
  }
}

/* ---------- blobs ---------- */
static void blob_send_begin(uint32_t id, const void *data, uint32_t total) {
  out_blob.id = id;
  out_blob.total = total;
  out_blob.data = data;
  out_blob.base = out_blob.next = 0;
  out_blob.acked = false;
  out_blob.progress = now_ms();
}

static void blob_send_tick(void) {
  if (!out_blob.id || out_blob.acked) return;
  double timeout = rtt > 0 ? (rtt * 3 > 200 ? rtt * 3 : 200) : 300;
  if (now_ms() - out_blob.progress > timeout) { out_blob.next = out_blob.base; out_blob.progress = now_ms(); } /* nothing moved: go back */
  uint8_t p[MAX_PACKET];
  int burst = 0;
  do {
    if (out_blob.next > out_blob.base + (uint32_t)WINDOW * CHUNK) break;
    if (out_blob.next >= out_blob.total && !(out_blob.total == 0 && out_blob.next == 0)) break;
    uint32_t len = out_blob.total - out_blob.next < CHUNK ? out_blob.total - out_blob.next : CHUNK;
    size_t at = header(p, T_BLOB);
    put32(p + at, out_blob.id); put32(p + at + 4, out_blob.total); put32(p + at + 8, out_blob.next); put16(p + at + 12, (uint16_t)len);
    at += 14;
    if (len) memcpy(p + at, out_blob.data + out_blob.next, len);
    send_peer(p, at + len);
    out_blob.next += len;
    if (!len) break; /* the empty file: one piece says so */
  } while (++burst < 64);
}

static void on_blob(const uint8_t *b, size_t n) {
  if (n < 14) return;
  uint32_t id = get32(b), total = get32(b + 4), off = get32(b + 8), len = get16(b + 12);
  if (n < 14 + len || total > (64u << 20)) return;
  bool wanted = (cfg.role == NP_GUEST) && (id == SRAM_BLOB || id == resync_id);
  if (!wanted) return;
  if (in_blob.id != id) { /* a new one */
    free(in_blob.data);
    memset(&in_blob, 0, sizeof in_blob);
    in_blob.id = id;
    in_blob.total = total;
    in_blob.data = malloc(total ? total : 1);
    if (!in_blob.data) { in_blob.id = 0; return; }
  }
  if (total != in_blob.total) return;
  if (off == in_blob.have && off + len <= total) {
    memcpy(in_blob.data + off, b + 14, len);
    in_blob.have += len;
  }
  if (in_blob.have == in_blob.total) in_blob.complete = true;
  uint8_t p[64];
  size_t at = header(p, T_BLOB_ACK);
  put32(p + at, id); put32(p + at + 4, in_blob.have);
  send_peer(p, at + 8);
}

static void on_blob_ack(const uint8_t *b, size_t n) {
  if (n < 8 || get32(b) != out_blob.id) return;
  uint32_t have = get32(b + 4);
  if (have > out_blob.base) { out_blob.base = have; out_blob.progress = now_ms(); }
  if (out_blob.next < out_blob.base) out_blob.next = out_blob.base;
  if (out_blob.base >= out_blob.total) out_blob.acked = true;
}

/* ---------- packets in ---------- */
static void send_hello(int type, const struct sockaddr_in *to) {
  uint8_t p[64];
  size_t at = header(p, type);
  p[at++] = (uint8_t)cfg.role;
  p[at++] = PROTOCOL;
  put64(p + at, cfg.rom_hash); at += 8;
  put64(p + at, cfg.options_hash); at += 8;
  send_to(to, p, at);
}

static void send_small(int type, uint32_t value) {
  uint8_t p[32];
  size_t at = header(p, type);
  put32(p + at, value);
  send_peer(p, at + 4);
}

static bool mismatch_reported;

static void on_input(const uint8_t *b, size_t n) {
  if (n < 22) return;
  long ack = (long)get32(b);
  uint8_t ep = b[4];
  long ck_frame = (long)get32(b + 5);
  uint64_t ck_hash = get64(b + 9);
  long first = (long)get32(b + 17);
  unsigned count = b[21];
  if (n < 22 + (size_t)count * 10) return;
  if (ack > remote_acked) remote_acked = ack;
  if (ep == epoch && ck_frame > peer_ck_frame) { peer_ck_frame = ck_frame; peer_ck_hash = ck_hash; }
  const uint8_t *p = b + 22;
  for (unsigned i = 0; i < count; i++, p += 10) {
    long f = first + (long)i;
    if (f != remote_have + 1) continue; /* already have it, or a gap (it comes again) */
    np_input *in = &remote_in[f % RING];
    in->buttons = get16(p);
    for (int k = 0; k < 4; k++) in->axis[k] = (int16_t)get16(p + 2 + 2 * k);
    remote_have = f;
  }
}

/* Reads every packet waiting (up to wait_ms for the first). */
static void pump(int wait_ms) {
  struct pollfd pfd = { sock, POLLIN, 0 };
  if (wait_ms > 0) poll(&pfd, 1, wait_ms);
  read_app();
  uint8_t buf[MAX_PACKET + 64];
  for (;;) {
    struct sockaddr_in from;
    socklen_t fl = sizeof from;
    ssize_t n = recvfrom(sock, buf, sizeof buf, 0, (struct sockaddr *)&from, &fl);
    if (n < 0) break;
    if (n < HDR || memcmp(buf, "DLN1", 4) || memcmp(buf + 5, cfg.session, 8)) continue;
    int type = buf[4];
    const uint8_t *b = buf + HDR;
    size_t len = (size_t)n - HDR;
    if (type == T_HELLO || type == T_HELLO_ACK) {
      if (len < 18 || b[0] == (uint8_t)cfg.role) continue; /* (our own echo on a shared machine) */
      if (b[1] != PROTOCOL) {
        if (!mismatch_reported) fail("version", "Your friend has a different version of Devious Licks. Both of you need the newest one (Settings > Update).");
        mismatch_reported = true;
        continue;
      }
      if (!have_peer) {
        peer = from;
        have_peer = true;
        fprintf(stderr, "[net] reached the friend at %s\n", addr_text(&from));
      }
      if (!same_addr(&from, &peer)) continue;
      if (!mismatch_reported && get64(b + 2) != cfg.rom_hash) {
        mismatch_reported = true;
        fail("game", "You and your friend have different game files. Both of you need the very same file (same version) for online play.");
      } else if (!mismatch_reported && get64(b + 10) != cfg.options_hash) {
        mismatch_reported = true;
        fail("settings", "Your game runs with different emulator settings than your friend's. Both of you need the newest version of Devious Licks.");
      }
      if (type == T_HELLO) { got_hello = true; send_hello(T_HELLO_ACK, &from); }
      else got_ack = true;
      last_heard = now_ms();
      n_received++;
      continue;
    }
    if (!have_peer || !same_addr(&from, &peer)) continue;
    last_heard = now_ms();
    n_received++;
    switch (type) {
      case T_PING: {
        uint8_t p[32];
        size_t at = header(p, T_PONG);
        memcpy(p + at, b, len >= 8 ? 8 : 0);
        send_peer(p, at + 8);
        break;
      }
      case T_PONG:
        if (len >= 8) {
          double sent;
          uint64_t raw = get64(b);
          memcpy(&sent, &raw, sizeof sent);
          double r = now_ms() - sent;
          if (r >= 0 && r < 10000 && (rtt < 0 || r < rtt)) rtt = r;
        }
        break;
      case T_START:
        if (cfg.role == NP_GUEST && len >= 5) {
          start_seen = true;
          delay = b[0] < 1 ? 1 : b[0] > 15 ? 15 : b[0];
          start_sram_total = get32(b + 1);
          if (ready_seen) send_small(T_READY, 0); /* our READY got lost: again */
        }
        break;
      case T_READY: if (cfg.role == NP_HOST) ready_seen = true; break;
      case T_INPUT: on_input(b, len); break;
      case T_BLOB: on_blob(b, len); if (cfg.role == NP_GUEST && ready_seen && in_blob.id == SRAM_BLOB) send_small(T_READY, 0); break;
      case T_BLOB_ACK: on_blob_ack(b, len); break;
      case T_RESYNC:
        if (cfg.role == NP_GUEST && len >= 12) {
          uint32_t id = get32(b);
          if (id == resync_finished_id) send_small(T_RESYNC_DONE, id); /* our DONE got lost */
          else if (id > resync_finished_id && (!resync_pending || id != resync_id)) {
            resync_id = id;
            resync_frame = (long)get32(b + 4);
            resync_raw = get32(b + 8);
            resync_pending = true;
          }
        }
        break;
      case T_RESYNC_DONE: if (cfg.role == NP_HOST && len >= 4 && get32(b) == resync_id) resync_done_seen = true; break;
      case T_BYE: peer_left = true; break;
      default: break;
    }
  }
}

/* ---------- connecting ---------- */
int np_connect(np_idle_fn idle) {
  double next_hello = 0, next_idle = 0, punching_since = 0;
  np_report("status", "\"phase\":\"waiting\"");
  while (!got_ack || !got_hello) {
    pump(5);
    if (err_code[0]) return -1;
    if (cancelled) return fail("cancelled", "Online play was cancelled.");
    if (now_ms() >= next_idle) { if (!idle()) return fail("cancelled", "Online play was cancelled."); next_idle = now_ms() + 15; }
    if ((have_peer_list || have_peer) && !punching_since) { punching_since = now_ms(); np_report("status", "\"phase\":\"connecting\""); }
    if (punching_since && now_ms() >= next_hello) {
      if (have_peer) send_hello(T_HELLO, &peer);
      else for (int i = 0; i < n_cands; i++) send_hello(T_HELLO, &cands[i]);
      next_hello = now_ms() + 100;
    }
    if (punching_since && now_ms() - punching_since > PUNCH_FOR_MS)
      return fail("unreachable", "Couldn't reach your friend's Mac. One of your networks blocks direct connections (common on phone hotspots and some office or school Wi-Fi). Try another network.");
  }
  /* Both ways work. A few pings for the round trip (the hellos above keep
   * being answered while the other side catches up). */
  double ping_until = now_ms() + 600, next_ping = 0;
  while (now_ms() < ping_until) {
    if (now_ms() >= next_ping) {
      uint8_t p[32];
      size_t at = header(p, T_PING);
      double t = now_ms();
      uint64_t raw;
      memcpy(&raw, &t, sizeof raw);
      put64(p + at, raw);
      send_peer(p, at + 8);
      send_hello(T_HELLO_ACK, &peer);
      next_ping = now_ms() + 60;
    }
    pump(5);
    if (err_code[0]) return -1;
    if (!idle() || cancelled) return fail("cancelled", "Online play was cancelled.");
  }
  if (rtt < 0) rtt = 150; /* no answer to any ping: assume a slow line */
  last_heard = now_ms();
  return 0;
}

/* ---------- starting together ---------- */
int np_start(void *sram, size_t sram_size, np_idle_fn idle) {
  double began = now_ms(), next_start = 0, next_idle = 0;
  if (cfg.role == NP_HOST) {
    if (cfg.fixed_delay > 0) delay = cfg.fixed_delay;
    else {
      double one_way_frames = (rtt / 2.0) / (1000.0 / 60.0);
      delay = (int)one_way_frames + 2; /* rounded up, and one frame for jitter */
      if (delay < 2) delay = 2;
      if (delay > 8) delay = 8;
    }
    blob_send_begin(SRAM_BLOB, sram, (uint32_t)(sram ? sram_size : 0));
    while (!ready_seen) {
      if (now_ms() >= next_start) {
        uint8_t p[32];
        size_t at = header(p, T_START);
        p[at++] = (uint8_t)delay;
        put32(p + at, out_blob.total);
        send_peer(p, at + 4);
        next_start = now_ms() + 100;
      }
      blob_send_tick();
      pump(2);
      if (peer_left) return fail("left", "Your friend left before the game started.");
      if (cancelled) return fail("cancelled", "Online play was cancelled.");
      if (now_ms() >= next_idle) { if (!idle()) return fail("cancelled", "Online play was cancelled."); next_idle = now_ms() + 15; }
      if (now_ms() - began > 45000) return fail("lost", "Lost the connection to your friend while starting the game.");
    }
    out_blob.id = 0;
  } else {
    while (!start_seen || !in_blob.complete || in_blob.id != SRAM_BLOB || in_blob.total != start_sram_total) {
      pump(5);
      if (peer_left) return fail("left", "Your friend left before the game started.");
      if (cancelled) return fail("cancelled", "Online play was cancelled.");
      if (now_ms() >= next_idle) { if (!idle()) return fail("cancelled", "Online play was cancelled."); next_idle = now_ms() + 15; }
      if (now_ms() - began > 45000) return fail("lost", "Lost the connection to your friend while starting the game.");
    }
    if (sram && sram_size) {
      memset(sram, 0, sram_size);
      memcpy(sram, in_blob.data, in_blob.total < sram_size ? in_blob.total : sram_size);
    }
    ready_seen = true;
    send_small(T_READY, 0);
  }
  /* The first `delay` frames have no presses from anyone yet: nothing held. */
  memset(local_in, 0, sizeof local_in);
  memset(remote_in, 0, sizeof remote_in);
  local_have = remote_have = delay;
  remote_acked = delay;
  last_heard = now_ms();
  np_report("connected", "\"rtt\":%.0f,\"delay\":%d,\"role\":\"%s\"", rtt, delay, cfg.role == NP_HOST ? "host" : "guest");
  return 0;
}

/* ---------- the game ---------- */
void np_set_local(long frame, const np_input *in) {
  if (frame != local_have + 1) return;
  local_in[frame % RING] = *in;
  local_have = frame;
}

long np_local_through(void) { return local_have; }

static void send_inputs(void) {
  uint8_t p[MAX_PACKET];
  size_t at = header(p, T_INPUT);
  long first = remote_acked + 1;
  if (first < local_have - (RING - 8)) first = local_have - (RING - 8);
  long last = local_have;
  if (last - first + 1 > MAX_SEND_FRAMES) last = first + MAX_SEND_FRAMES - 1;
  unsigned count = last >= first ? (unsigned)(last - first + 1) : 0;
  put32(p + at, (uint32_t)remote_have); at += 4;
  p[at++] = epoch;
  put32(p + at, (uint32_t)my_ck_frame); at += 4;
  put64(p + at, my_ck_hash); at += 8;
  put32(p + at, (uint32_t)first); at += 4;
  p[at++] = (uint8_t)count;
  for (unsigned i = 0; i < count; i++) {
    const np_input *in = &local_in[(first + (long)i) % RING];
    put16(p + at, in->buttons);
    for (int k = 0; k < 4; k++) put16(p + at + 2 + 2 * k, (uint16_t)in->axis[k]);
    at += 10;
  }
  send_peer(p, at);
}

enum np_wait np_wait_frame(long frame, np_idle_fn idle) {
  send_inputs();
  double began = now_ms(), next_send = now_ms() + 12, next_idle = now_ms() + 15;
  bool stalled = false;
  for (;;) {
    pump(0);
    if (peer_left) { fail("left", "Your friend left the game."); return NP_LOST; }
    if (cfg.role == NP_GUEST && resync_pending) return NP_RESYNC_INCOMING;
    if (remote_have >= frame) {
      if (stalled) send_inputs(); /* the ack moved on */
      return NP_READY;
    }
    if (!stalled && now_ms() - began > 4) { stalled = true; n_stalls++; }
    /* (the first frames can take the other Mac a while: it prepares the game's graphics) */
    double lost_after = frame < 30 ? 4 * LOST_AFTER_MS : LOST_AFTER_MS;
    if (now_ms() - last_heard > lost_after) {
      fail("lost", "Lost the connection to your friend: nothing has come from their Mac for %d seconds.", (int)(lost_after / 1000));
      return NP_LOST;
    }
    if (now_ms() >= next_send) { send_inputs(); next_send = now_ms() + 12; }
    if (now_ms() >= next_idle) {
      if (!idle()) return NP_STOP;
      next_idle = now_ms() + 15;
    }
    pump(2);
  }
}

void np_inputs(long frame, np_input out[2]) {
  const np_input *mine = &local_in[frame % RING], *theirs = &remote_in[frame % RING];
  out[0] = cfg.role == NP_HOST ? *mine : *theirs;
  out[1] = cfg.role == NP_HOST ? *theirs : *mine;
}

static uint64_t fingerprint(const void *data, size_t size) {
  const uint8_t *p = data;
  uint64_t h = 0x9E3779B97F4A7C15ULL ^ size;
  size_t i = 0;
  for (; i + 8 <= size; i += 8) {
    uint64_t w;
    memcpy(&w, p + i, 8);
    h = (h ^ w) * 0xff51afd7ed558ccdULL;
    h ^= h >> 32;
  }
  for (; i < size; i++) h = (h ^ p[i]) * 0x100000001b3ULL;
  return h;
}

bool np_frame_done(long frame, const void *ram, size_t ram_size) {
  if (frame % cfg.check_every == 0 && ram && ram_size) {
    my_ck_frame = frame;
    my_ck_hash = fingerprint(ram, ram_size);
    if (cfg.role == NP_HOST) {
      host_cks[(frame / cfg.check_every) % 16].frame = frame;
      host_cks[(frame / cfg.check_every) % 16].hash = my_ck_hash;
    }
  }
  if (cfg.role != NP_HOST || peer_ck_frame <= checked_through || peer_ck_frame <= last_resync_frame) return false;
  for (int i = 0; i < 16; i++) {
    if (host_cks[i].frame != peer_ck_frame) continue;
    checked_through = peer_ck_frame;
    n_checks++;
    if (host_cks[i].hash == peer_ck_hash) return false;
    fprintf(stderr, "[net] the two games drifted apart by frame %ld (fingerprints %016llx here, %016llx there): sending this game's state\n", peer_ck_frame,
            (unsigned long long)host_cks[i].hash, (unsigned long long)peer_ck_hash);
    return true;
  }
  return false;
}

/* The state is mostly runs of zeros (unused console memory): those are sent
 * as a count. Format: repeated [literal length (4)][literal bytes][zero run (4)]. */
static uint8_t *pack_zeros(const uint8_t *in, size_t n, size_t *out_len) {
  uint8_t *out = malloc(n + n / 8 + 64);
  if (!out) return NULL;
  size_t i = 0, o = 0;
  while (i < n) {
    size_t lit = i;
    while (lit < n) { /* a literal ends where at least 32 zeros begin */
      if (in[lit] == 0) {
        size_t z = lit;
        while (z < n && in[z] == 0 && z - lit < 32) z++;
        if (z - lit >= 32 || z == n) break;
        lit = z;
      } else lit++;
    }
    size_t zeros = lit;
    while (zeros < n && in[zeros] == 0) zeros++;
    put32(out + o, (uint32_t)(lit - i)); o += 4;
    memcpy(out + o, in + i, lit - i); o += lit - i;
    put32(out + o, (uint32_t)(zeros - lit)); o += 4;
    i = zeros;
  }
  *out_len = o;
  return out;
}

static bool unpack_zeros(const uint8_t *in, size_t n, uint8_t *out, size_t raw) {
  size_t i = 0, o = 0;
  while (i < n) {
    if (i + 4 > n) return false;
    size_t lit = get32(in + i); i += 4;
    if (i + lit > n || o + lit > raw) return false;
    memcpy(out + o, in + i, lit); i += lit; o += lit;
    if (i + 4 > n) return false;
    size_t z = get32(in + i); i += 4;
    if (o + z > raw) return false;
    memset(out + o, 0, z); o += z;
  }
  return o == raw;
}

int np_resync_send(long frame, const void *state, size_t size, np_idle_fn idle) {
  size_t packed_len = 0;
  uint8_t *packed = pack_zeros(state, size, &packed_len);
  if (!packed) return fail("memory", "Out of memory while sending the game state.");
  resync_id = STATE_BLOB + epoch + 1u;
  resync_frame = frame;
  resync_done_seen = false;
  n_resyncs++;
  fprintf(stderr, "[net] sending the state of frame %ld (%zu bytes, %zu packed)\n", frame, size, packed_len);
  np_report("status", "\"phase\":\"resync\"");
  blob_send_begin(resync_id, packed, (uint32_t)packed_len);
  double began = now_ms(), next_note = 0, next_idle = 0;
  int result = 0;
  while (!resync_done_seen) {
    if (now_ms() >= next_note) {
      uint8_t p[32];
      size_t at = header(p, T_RESYNC);
      put32(p + at, resync_id); put32(p + at + 4, (uint32_t)frame); put32(p + at + 8, (uint32_t)size);
      send_peer(p, at + 12);
      send_inputs();
      next_note = now_ms() + 100;
    }
    blob_send_tick();
    pump(1);
    if (peer_left) { result = fail("left", "Your friend left the game."); break; }
    if (now_ms() >= next_idle) { if (!idle()) { result = fail("cancelled", "Online play was stopped."); break; } next_idle = now_ms() + 15; }
    if (now_ms() - began > 90000 || now_ms() - last_heard > LOST_AFTER_MS) { result = fail("lost", "Lost the connection to your friend while putting the two games back in step."); break; }
  }
  out_blob.id = 0;
  free(packed);
  if (result == 0) {
    epoch++;
    last_resync_frame = frame;
    peer_ck_frame = 0;
    checked_through = frame;
    fprintf(stderr, "[net] the friend took over the state of frame %ld after %.1f s\n", frame, (now_ms() - began) / 1000.0);
    np_report("status", "\"phase\":\"playing\"");
  }
  return result;
}

static uint8_t *resync_buf;

int np_resync_receive(long *frame, const void **state, size_t *size, np_idle_fn idle) {
  double began = now_ms(), next_idle = 0;
  np_report("status", "\"phase\":\"resync\"");
  while (!(in_blob.id == resync_id && in_blob.complete)) {
    pump(2);
    send_inputs();
    if (peer_left) return fail("left", "Your friend left the game.");
    if (now_ms() >= next_idle) { if (!idle()) return fail("cancelled", "Online play was stopped."); next_idle = now_ms() + 15; }
    if (now_ms() - began > 90000 || now_ms() - last_heard > LOST_AFTER_MS) return fail("lost", "Lost the connection to your friend while putting the two games back in step.");
  }
  free(resync_buf);
  resync_buf = malloc(resync_raw ? resync_raw : 1);
  if (!resync_buf || !unpack_zeros(in_blob.data, in_blob.total, resync_buf, resync_raw)) return fail("resync", "The game state from your friend's Mac arrived damaged.");
  *frame = resync_frame;
  *state = resync_buf;
  *size = resync_raw;
  return 0;
}

void np_resync_done(void) {
  resync_finished_id = resync_id;
  resync_pending = false;
  epoch++;
  last_resync_frame = resync_frame;
  my_ck_frame = 0;
  n_resyncs++;
  for (int i = 0; i < 3; i++) send_small(T_RESYNC_DONE, resync_id);
  free(in_blob.data);
  memset(&in_blob, 0, sizeof in_blob);
  np_report("status", "\"phase\":\"playing\"");
}

void np_linger(int ms) {
  double until = now_ms() + ms, next_send = 0;
  while (now_ms() < until && !peer_left) {
    if (now_ms() >= next_send) { send_inputs(); next_send = now_ms() + 12; }
    pump(4);
  }
}

void np_bye(void) {
  if (sock < 0 || !have_peer) return;
  uint8_t p[32];
  size_t at = header(p, T_BYE);
  p[at++] = 0;
  for (int i = 0; i < 3; i++) send_peer(p, at);
}

void np_stats(char *buf, size_t len) {
  snprintf(buf, len, "round trip %.0f ms, delay %d frames, %lu packets sent, %lu received, waited for the friend on %lu frames, %lu fingerprints compared, %lu resyncs",
           rtt, delay, n_sent, n_received, n_stalls, n_checks, n_resyncs);
}
