/*
 * fw_client.c - TCP/IP firmware update client for the STM32 card (Linux)
 *
 * Build:  gcc -Wall -Wextra -O2 -o fw_client fw_client.c
 * Run:    ./fw_client <card_ip> <card_type> [hex_folder]
 *   e.g.  ./fw_client 10.1.60.120 0407
 *         ./fw_client 10.1.60.120 0x0429 ./release
 *
 *   card_ip    : IP address of the card
 *   card_type  : expected card type, always read as hex ("0407" = "0x0407")
 *   hex_folder : folder with the two hex files (default: current folder)
 *                  <name>_SEC1.hex   firmware linked for app1
 *                  <name>_SEC2.hex   firmware linked for app2
 *
 * Protocol
 *   client -> "RF"             start request
 *   card   -> "RS1" / "RS2"    card is running app1 / app2
 *                              RS1 -> send *_SEC2.hex,  RS2 -> send *_SEC1.hex
 *   card   -> "A0"             ready
 *   client -> one hex line + '\n', then waits for the reply
 *   card   -> "A<n>"           line n received and written to flash
 *   card   -> "EF"             end-of-file record received: update complete
 *   card   -> "E0" .. "E6"     error (see card_errors[] below)
 *   client -> "TRY"            on abort: puts the card back into idle state
 *
 * Firmware ID (newer firmware only)
 *   16 bytes in the image: magic 0xA5C3F00D, card type, software version, reserved
 *   (32-bit little-endian each, so the magic appears in the hex as 0DF0C3A5).
 *   It is searched in the first MAGIC_SEARCH_LINES lines of the file.
 *   Not found -> old firmware: the file is sent without the card-type check.
 *
 * Exit codes
 *   0  update finished
 *   1  wrong arguments, hex file missing or broken
 *   2  connection problem / no reply from the card
 *   3  hex file is for another card type
 *   10..16  card reported E0..E6
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <time.h>
#include <unistd.h>
#include <dirent.h>
#include <poll.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>

/* ---- settings ------------------------------------------------------------ */
#define SERVER_PORT          23
#define CONNECT_TIMEOUT_S    10
#define REPLY_TIMEOUT_MS     10000   /* waiting for RS1/RS2 and A0                 */
#define ACK_TIMEOUT_MS       60000   /* per line; the first line includes erasing  */
#define MAGIC_SEARCH_LINES   30      /* firmware ID is searched in these lines     */
#define MAX_LINE_TO_CARD     100     /* card reads at most 100 bytes per recv()    */
#define LINE_BUF_SIZE        1024
#define BAR_WIDTH            50

#define FW_MAGIC             0xA5C3F00Du

enum {
    EXIT_OK         = 0,
    EXIT_USAGE      = 1,
    EXIT_NET        = 2,
    EXIT_WRONG_CARD = 3,
    EXIT_CARD_ERR   = 10   /* + error number */
};

/* Error codes sent by the card (Table 2) */
static const char *const card_errors[] = {
    /* E0 */ "Flash erase failed (immediately or reported by the erase callback).",
    /* E1 */ "Timeout: the card received no data for 40 seconds.",
    /* E2 */ "Wrong target: the device ID is not the supported STM32F429.",
    /* E3 */ "The image does not start in the expected flash region (0x0800xxxx).",
    /* E4 */ "Invalid hex line: bad character, wrong length, bad record type, "
             "checksum error or incomplete-line timeout.",
    /* E5 */ "Flash programming failed. The update is aborted and the connection is closed.",
    /* E6 */ "The boot-bank option could not be changed. The card keeps running its current firmware.",
};
#define NUM_CARD_ERRORS ((long)(sizeof card_errors / sizeof card_errors[0]))

/* ======================================================================== */
/*  Output: progress bar and error messages below it                        */
/* ======================================================================== */

static bool bar_active = false;
static int  bar_last_pct = -1;

static void bar_draw(long done, long total)
{
    int pct = (total > 0) ? (int)(done * 100 / total) : 100;

    /* On a terminal redraw for every line; in a log file only when % changes */
    if (!isatty(STDOUT_FILENO) && pct == bar_last_pct)
        return;
    bar_last_pct = pct;

    int filled = pct * BAR_WIDTH / 100;
    printf("\r[");
    for (int i = 0; i < BAR_WIDTH; i++)
        putchar(i < filled ? '#' : '-');
    printf("] %3d%%  line %ld/%ld", pct, done, total);
    fflush(stdout);
    bar_active = true;
}

/* Redraw now even in a log file (used before an error message). */
static void bar_force(long done, long total)
{
    if (!bar_active) return;
    bar_last_pct = -1;
    if (isatty(STDOUT_FILENO)) bar_draw(done, total);
    else {
        int pct = (total > 0) ? (int)(done * 100 / total) : 100;
        int filled = pct * BAR_WIDTH / 100;
        printf("\r[");
        for (int i = 0; i < BAR_WIDTH; i++) putchar(i < filled ? '#' : '-');
        printf("] %3d%%  line %ld/%ld", pct, done, total);
        fflush(stdout);
    }
}

/* Finish the bar line so the next message appears below it. */
static void bar_end(void)
{
    if (bar_active) {
        putchar('\n');
        fflush(stdout);
        bar_active = false;
    }
}

/* Print an error (below the bar if one is shown). */
static void report(const char *fmt, ...)
{
    va_list ap;
    bar_end();
    fflush(stdout);
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
}

static int report_card_error(long code)
{
    const char *why = (code >= 0 && code < NUM_CARD_ERRORS) ? card_errors[code]
                                                            : "Unknown error code.";
    report("Error E%ld: %s\n", code, why);
    return EXIT_CARD_ERR + (int)code;
}

/* ======================================================================== */
/*  Network                                                                 */
/* ======================================================================== */

static long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* Send the whole buffer (send() may write only part of it). */
static int send_all(int sock, const char *buf, size_t len)
{
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(sock, buf + sent, len - sent, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        sent += (size_t)n;
    }
    return 0;
}

/* Tell the card to drop the transfer and go back to idle, then disconnect. */
static void abort_update(int sock)
{
    (void)send_all(sock, "TRY", 3);   /* may fail if the card already closed */
    close(sock);
}

static int connect_to(const struct sockaddr_in *addr, const char *ip)
{
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) {
        report("Error: socket(): %s\n", strerror(errno));
        return -1;
    }

    /* On Linux SO_SNDTIMEO also limits how long connect() waits */
    struct timeval tv = { CONNECT_TIMEOUT_S, 0 };
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);

    if (connect(s, (const struct sockaddr *)addr, sizeof *addr) < 0) {
        int e = (errno == EINPROGRESS) ? ETIMEDOUT : errno;
        report("Error: cannot connect to %s:%d: %s\n", ip, SERVER_PORT, strerror(e));
        close(s);
        return -1;
    }

    int one = 1;   /* send each hex line immediately */
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    return s;
}

/* ---- receiving messages from the card ------------------------------------
 * TCP is a byte stream: "RS1" and "A0" may arrive together, an ack may arrive
 * in two pieces ("A1" + "2"), and an error may be followed by an ack ("E0A1").
 * So all received bytes go into a buffer and are split into messages here.  */

typedef struct {
    int    sock;
    char   buf[512];
    size_t len;
} rx_t;

typedef enum {
    MSG_RS1, MSG_RS2, MSG_ACK, MSG_EF, MSG_ERR,      /* messages from the card */
    MSG_TIMEOUT, MSG_CLOSED, MSG_NETERR              /* no message             */
} msg_type_t;

typedef struct {
    msg_type_t type;
    long       value;   /* line number for MSG_ACK, error number for MSG_ERR */
} msg_t;

/* Wait up to timeout_ms for more bytes.
 * Returns 1 = got bytes, 0 = timeout, -1 = connection closed, -2 = error */
static int rx_more(rx_t *rx, int timeout_ms)
{
    if (rx->len == sizeof rx->buf)          /* full of garbage: drop it */
        rx->len = 0;

    struct pollfd p = { .fd = rx->sock, .events = POLLIN };
    int r;
    do {
        r = poll(&p, 1, timeout_ms < 0 ? 0 : timeout_ms);
    } while (r < 0 && errno == EINTR);
    if (r == 0) return 0;
    if (r < 0)  return -2;

    ssize_t n = recv(rx->sock, rx->buf + rx->len, sizeof rx->buf - rx->len, 0);
    if (n == 0) return -1;
    if (n < 0)  return (errno == EINTR || errno == EAGAIN) ? 1 : -2;
    rx->len += (size_t)n;
    return 1;
}

static void rx_drop(rx_t *rx, size_t n)
{
    memmove(rx->buf, rx->buf + n, rx->len - n);
    rx->len -= n;
}

/* Return the next complete message, or MSG_TIMEOUT / MSG_CLOSED / MSG_NETERR.
 * expect_ack: the ack number we are waiting for (-1 if none). It is used to know
 * when an ack is complete: "A1" is incomplete while waiting for "A12".        */
static msg_t next_msg(rx_t *rx, int timeout_ms, long expect_ack)
{
    long  deadline = now_ms() + timeout_ms;
    msg_t m = { MSG_TIMEOUT, 0 };

    for (;;) {
        /* skip NUL bytes, line ends and anything that cannot start a message */
        size_t skip = 0;
        while (skip < rx->len && rx->buf[skip] != 'R' && rx->buf[skip] != 'A' &&
               rx->buf[skip] != 'E')
            skip++;
        rx_drop(rx, skip);

        if (rx->len > 0) {
            char *b = rx->buf;

            if (b[0] == 'R') {                                   /* RS1 / RS2 */
                if (rx->len >= 2 && b[1] != 'S') { rx_drop(rx, 1); continue; }
                if (rx->len >= 3) {
                    if (b[2] == '1' || b[2] == '2') {
                        m.type = (b[2] == '1') ? MSG_RS1 : MSG_RS2;
                        rx_drop(rx, 3);
                        return m;
                    }
                    rx_drop(rx, 1);
                    continue;
                }
            } else if (b[0] == 'E') {                            /* EF / E<n> */
                if (rx->len >= 2) {
                    if (b[1] == 'F') {
                        m.type = MSG_EF;
                        rx_drop(rx, 2);
                        return m;
                    }
                    if (isdigit((unsigned char)b[1])) {
                        m.type  = MSG_ERR;
                        m.value = b[1] - '0';
                        rx_drop(rx, 2);
                        return m;
                    }
                    rx_drop(rx, 1);
                    continue;
                }
            } else {                                             /* A<number> */
                size_t d = 1;
                while (d < rx->len && isdigit((unsigned char)rx->buf[d])) d++;
                if (d == 1 && rx->len > 1) { rx_drop(rx, 1); continue; }  /* 'A' + no digit */
                if (d > 1) {
                    bool complete = (d < rx->len);   /* a non-digit follows */
                    if (!complete) {
                        /* digits reach the end of what we have: the number may
                         * still be on its way ("A1" + "2") */
                        char   exp[24];
                        size_t have = d - 1;
                        if (expect_ack >= 0) {
                            snprintf(exp, sizeof exp, "%ld", expect_ack);
                            complete = !(have < strlen(exp) &&
                                         memcmp(exp, rx->buf + 1, have) == 0);
                        } else {
                            complete = (rx_more(rx, 50) != 1);
                            if (!complete) continue;
                        }
                    }
                    if (!complete) goto need_more;
                    char num[24];
                    size_t nd = d - 1 < sizeof num - 1 ? d - 1 : sizeof num - 1;
                    memcpy(num, rx->buf + 1, nd);
                    num[nd] = '\0';
                    m.type  = MSG_ACK;
                    m.value = strtol(num, NULL, 10);
                    rx_drop(rx, d);
                    return m;
                }
            }
        }

need_more:
        ;
        int r = rx_more(rx, (int)(deadline - now_ms()));
        if (r == 0)  { m.type = MSG_TIMEOUT; return m; }
        if (r == -1) { m.type = MSG_CLOSED;  return m; }
        if (r == -2) { m.type = MSG_NETERR;  return m; }
    }
}

/* Explain a message that was not the one we waited for. Returns an exit code. */
static int report_unexpected(msg_t m, const char *waiting_for, int timeout_ms)
{
    switch (m.type) {
    case MSG_ERR:     return report_card_error(m.value);
    case MSG_TIMEOUT: report("Error: no reply from the card for %d s while waiting for %s.\n",
                             timeout_ms / 1000, waiting_for);
                      return EXIT_NET;
    case MSG_CLOSED:  report("Error: the card closed the connection while waiting for %s.\n",
                             waiting_for);
                      return EXIT_NET;
    case MSG_NETERR:  report("Error: network error while waiting for %s: %s\n",
                             waiting_for, strerror(errno));
                      return EXIT_NET;
    case MSG_RS1:
    case MSG_RS2:     report("Error: unexpected \"RS%d\" while waiting for %s.\n",
                             m.type == MSG_RS1 ? 1 : 2, waiting_for);
                      return EXIT_NET;
    case MSG_ACK:     report("Error: unexpected \"A%ld\" while waiting for %s.\n",
                             m.value, waiting_for);
                      return EXIT_NET;
    case MSG_EF:      report("Error: unexpected \"EF\" while waiting for %s.\n", waiting_for);
                      return EXIT_NET;
    }
    return EXIT_NET;
}

/* ======================================================================== */
/*  Hex file                                                                */
/* ======================================================================== */

typedef struct {
    char **line;    /* non-empty lines, without '\r' / '\n' */
    long   count;
} hexfile_t;

typedef struct {
    uint8_t  len;
    uint16_t off;
    uint8_t  type;
    uint8_t  data[255];
} hexrec_t;

static int hexval(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

/* Decode one ":LLAAAATT<data>CC" line. Returns NULL if valid, else the reason. */
static const char *decode_record(const char *s, hexrec_t *r)
{
    size_t  n = strlen(s), nb, i;
    uint8_t b[5 + 255], sum = 0;

    if (n == 0 || s[0] != ':')      return "does not start with ':'";
    if (n < 11 || ((n - 1) & 1u))   return "wrong length";
    nb = (n - 1) / 2;
    if (nb > sizeof b)              return "line too long";
    for (i = 0; i < nb; i++) {
        int hi = hexval((unsigned char)s[1 + 2 * i]);
        int lo = hexval((unsigned char)s[2 + 2 * i]);
        if (hi < 0 || lo < 0)       return "bad character";
        b[i] = (uint8_t)((hi << 4) | lo);
        sum  = (uint8_t)(sum + b[i]);
    }
    if (nb != (size_t)b[0] + 5u)    return "byte count does not match the line length";
    if (sum != 0)                   return "checksum error";
    if (b[3] > 5)                   return "unknown record type";

    r->len  = b[0];
    r->off  = (uint16_t)((b[1] << 8) | b[2]);
    r->type = b[3];
    memcpy(r->data, &b[4], b[0]);
    return NULL;
}

static void free_hex(hexfile_t *hf)
{
    for (long i = 0; i < hf->count; i++) free(hf->line[i]);
    free(hf->line);
    hf->line  = NULL;
    hf->count = 0;
}

/* Read and check the whole file before anything is sent. */
static int load_hex(const char *path, hexfile_t *hf)
{
    char  buf[LINE_BUF_SIZE];
    long  lineno = 0, cap = 0;
    bool  eof_seen = false;
    FILE *f = fopen(path, "r");

    hf->line  = NULL;
    hf->count = 0;
    if (f == NULL) {
        report("Error: cannot open \"%s\": %s\n", path, strerror(errno));
        return -1;
    }

    while (fgets(buf, sizeof buf, f) != NULL) {
        size_t   n = strlen(buf);
        hexrec_t r;
        const char *why;

        lineno++;
        if (n == sizeof buf - 1 && buf[n - 1] != '\n' && !feof(f)) {
            report("Error: %s, line %ld: line too long.\n", path, lineno);
            goto fail;
        }
        while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' ||
                         buf[n - 1] == ' '  || buf[n - 1] == '\t'))
            buf[--n] = '\0';
        if (n == 0) continue;                         /* skip empty lines */

        if (eof_seen) {
            report("Error: %s, line %ld: data after the end-of-file record.\n", path, lineno);
            goto fail;
        }
        why = decode_record(buf, &r);
        if (why != NULL) {
            report("Error: %s, line %ld: invalid hex line (%s).\n", path, lineno, why);
            goto fail;
        }
        if (n + 1 > MAX_LINE_TO_CARD) {
            report("Error: %s, line %ld: %zu bytes with '\\n', the card accepts at most %d.\n",
                   path, lineno, n + 1, MAX_LINE_TO_CARD);
            goto fail;
        }
        if (r.type == 0x01) eof_seen = true;

        if (hf->count == cap) {
            long   ncap = cap ? cap * 2 : 1024;
            char **nl   = realloc(hf->line, (size_t)ncap * sizeof *nl);
            if (nl == NULL) { report("Error: out of memory.\n"); goto fail; }
            hf->line = nl;
            cap      = ncap;
        }
        hf->line[hf->count] = strdup(buf);
        if (hf->line[hf->count] == NULL) { report("Error: out of memory.\n"); goto fail; }
        hf->count++;
    }
    if (ferror(f)) {
        report("Error: reading \"%s\" failed.\n", path);
        goto fail;
    }
    if (!eof_seen) {
        report("Error: %s: no end-of-file record (:00000001FF). Is the file complete?\n", path);
        goto fail;
    }
    fclose(f);
    return 0;

fail:
    fclose(f);
    free_hex(hf);
    return -1;
}

/* ---- firmware ID --------------------------------------------------------- */

typedef struct {
    bool     found;
    long     line;        /* 1-based line number of the magic */
    uint32_t addr;
    uint32_t card_type;
    uint32_t version;
} fw_id_t;

typedef struct {
    uint32_t addr;
    uint8_t  len;
    uint8_t  data[255];
    long     line;
} idrec_t;

static bool byte_at(const idrec_t *rec, int nrec, uint32_t addr, uint8_t *out)
{
    for (int i = 0; i < nrec; i++)
        if (addr >= rec[i].addr && addr - rec[i].addr < rec[i].len) {
            *out = rec[i].data[addr - rec[i].addr];
            return true;
        }
    return false;
}

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* Look for the bytes 0D F0 C3 A5 (magic, 4-byte aligned) in the data of the
 * first MAGIC_SEARCH_LINES lines. Card type and version are the next 8 bytes
 * (two extra lines are read in case they continue on the following line). */
static fw_id_t find_fw_id(const hexfile_t *hf)
{
    static idrec_t rec[MAGIC_SEARCH_LINES + 2];
    fw_id_t  id = { 0 };
    uint32_t upper = 0;
    int      nrec = 0;
    long     limit = hf->count < MAGIC_SEARCH_LINES + 2 ? hf->count : MAGIC_SEARCH_LINES + 2;

    for (long i = 0; i < limit; i++) {
        hexrec_t r;
        if (decode_record(hf->line[i], &r) != NULL) continue;   /* already checked */
        if (r.type == 0x04) upper = (uint32_t)((r.data[0] << 8) | r.data[1]) << 16;
        if (r.type == 0x02) upper = (uint32_t)((r.data[0] << 8) | r.data[1]) << 4;
        if (r.type == 0x00 && r.len > 0) {
            rec[nrec].addr = upper + r.off;
            rec[nrec].len  = r.len;
            rec[nrec].line = i + 1;
            memcpy(rec[nrec].data, r.data, r.len);
            nrec++;
        }
    }

    for (int i = 0; i < nrec; i++) {
        if (rec[i].line > MAGIC_SEARCH_LINES) break;
        for (uint32_t k = 0; k < rec[i].len; k++) {
            uint32_t a = rec[i].addr + k;
            uint8_t  b[12];
            bool     all = true;

            if (a & 3u) continue;                       /* must be 4-byte aligned */
            for (int j = 0; j < 12 && all; j++)
                all = byte_at(rec, nrec, a + (uint32_t)j, &b[j]);
            if (!all || le32(b) != FW_MAGIC) continue;

            id.found     = true;
            id.line      = rec[i].line;
            id.addr      = a;
            id.card_type = le32(b + 4);
            id.version   = le32(b + 8);
            return id;
        }
    }
    return id;
}

/* ---- choose the file: name ends with <suffix>.hex ------------------------ */

static int find_hex(const char *folder, const char *suffix, char *out, size_t outsz)
{
    char           want[32], full[PATH_MAX];
    size_t         wl;
    int            found = 0;
    struct dirent *e;
    DIR           *d = opendir(folder);

    if (d == NULL) {
        report("Error: cannot open folder \"%s\": %s\n", folder, strerror(errno));
        return -1;
    }
    snprintf(want, sizeof want, "%s.hex", suffix);
    wl = strlen(want);

    while ((e = readdir(d)) != NULL) {
        size_t      nl = strlen(e->d_name);
        struct stat st;

        if (nl < wl || strcasecmp(e->d_name + nl - wl, want) != 0) continue;
        if ((size_t)snprintf(full, sizeof full, "%s/%s", folder, e->d_name) >= sizeof full) continue;
        if (stat(full, &st) != 0 || !S_ISREG(st.st_mode)) continue;

        found++;
        if (found == 1) {
            snprintf(out, outsz, "%s", full);
        } else {
            if (found == 2)
                report("Error: more than one *%s file in \"%s\", keep only one:\n  %s\n",
                       want, folder, out);
            fprintf(stderr, "  %s\n", full);
        }
    }
    closedir(d);

    if (found == 0) {
        report("Error: no *%s file found in \"%s\".\n", want, folder);
        return -1;
    }
    return (found == 1) ? 0 : -1;
}

/* ======================================================================== */
/*  main                                                                    */
/* ======================================================================== */

int main(int argc, char *argv[])
{
    if (argc < 3 || argc > 4) {
        fprintf(stderr,
                "Usage: %s <card_ip> <card_type> [hex_folder]\n"
                "  card_type  : hex, e.g. 0407 or 0x0407\n"
                "  hex_folder : holds <name>_SEC1.hex and <name>_SEC2.hex (default: .)\n",
                argv[0]);
        return EXIT_USAGE;
    }

    const char *ip     = argv[1];
    const char *folder = (argc == 4) ? argv[3] : ".";

    /* ---- 0. check the arguments ---- */
    char         *end;
    unsigned long card_type;
    errno     = 0;
    card_type = strtoul(argv[2], &end, 16);
    if (errno != 0 || end == argv[2] || *end != '\0' || card_type > 0xFFFFFFFFul) {
        fprintf(stderr, "Error: invalid card type \"%s\" (expected hex, e.g. 0407).\n", argv[2]);
        return EXIT_USAGE;
    }

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_port   = htons(SERVER_PORT);
    if (inet_pton(AF_INET, ip, &addr.sin_addr) != 1) {
        fprintf(stderr, "Error: invalid IP address \"%s\".\n", ip);
        return EXIT_USAGE;
    }

    /* ---- 1. connect ---- */
    int sock = connect_to(&addr, ip);
    if (sock < 0) return EXIT_NET;
    printf("Connected to %s:%d\n", ip, SERVER_PORT);

    rx_t      rx = { .sock = sock, .len = 0 };
    msg_t     m;
    hexfile_t hf = { NULL, 0 };
    int       status;

    /* ---- 2. start request: the card says which app it is running ---- */
    if (send_all(sock, "RF", 2) < 0) {
        report("Error: sending RF failed: %s\n", strerror(errno));
        close(sock);
        return EXIT_NET;
    }
    printf("Start request (RF) sent.\n");

    m = next_msg(&rx, REPLY_TIMEOUT_MS, -1);
    if (m.type != MSG_RS1 && m.type != MSG_RS2) {
        status = report_unexpected(m, "RS1/RS2", REPLY_TIMEOUT_MS);
        abort_update(sock);
        return status;
    }
    int         running = (m.type == MSG_RS1) ? 1 : 2;
    const char *suffix  = (running == 1) ? "_SEC2" : "_SEC1";
    printf("Card reply: RS%d (running app%d) -> sending the *%s.hex file\n",
           running, running, suffix);

    /* ---- 3. choose, open and check the hex file ---- */
    char path[PATH_MAX];
    if (find_hex(folder, suffix, path, sizeof path) < 0 || load_hex(path, &hf) < 0) {
        abort_update(sock);
        return EXIT_USAGE;
    }
    printf("File: %s (%ld lines)\n", path, hf.count);

    /* ---- 4. firmware ID: card type and software version ---- */
    fw_id_t id = find_fw_id(&hf);
    if (id.found) {
        printf("Firmware ID found on line %ld (address 0x%08X)\n", id.line, (unsigned)id.addr);
        printf("  Card type        : 0x%04X\n", (unsigned)id.card_type);
        printf("  Software version : %u.%u.%u (0x%08X)\n",
               (unsigned)(id.version >> 16) & 0xFFu, (unsigned)(id.version >> 8) & 0xFFu,
               (unsigned)id.version & 0xFFu, (unsigned)id.version);
        if (id.card_type != (uint32_t)card_type) {
            report("Error: this is not the related file you uploaded.\n"
                   "       The file is for card type 0x%04X, but card type 0x%04lX was given.\n",
                   (unsigned)id.card_type, card_type);
            free_hex(&hf);
            abort_update(sock);
            return EXIT_WRONG_CARD;
        }
        printf("  Card type matches.\n");
    } else {
        printf("No firmware ID in the first %d lines: old firmware, "
               "sending without card-type check.\n", MAGIC_SEARCH_LINES);
    }

    /* ---- 5. wait until the card is ready (A0) ---- */
    m = next_msg(&rx, REPLY_TIMEOUT_MS, 0);
    if (m.type != MSG_ACK || m.value != 0) {
        status = report_unexpected(m, "A0 (card ready)", REPLY_TIMEOUT_MS);
        free_hex(&hf);
        abort_update(sock);
        return status;
    }

    /* ---- 6. send line by line, wait for A<n> after each one ---- */
    printf("Sending...\n");
    status = EXIT_NET;
    bool finished = false;
    bar_draw(0, hf.count);

    for (long i = 0; i < hf.count && !finished; i++) {
        char   out[LINE_BUF_SIZE + 2];
        long   no     = i + 1;
        bool   is_eof = (no == hf.count);    /* load_hex(): EOF record is the last line */
        size_t n      = (size_t)snprintf(out, sizeof out, "%s\n", hf.line[i]);

        if (send_all(sock, out, n) < 0) {
            bar_force(no - 1, hf.count);
            report("Error: sending line %ld failed: %s\n", no, strerror(errno));
            break;
        }

        m = next_msg(&rx, ACK_TIMEOUT_MS, no);

        if (m.type == MSG_ACK && m.value == no) {           /* line written */
            bar_draw(no, hf.count);
            if (is_eof) finished = true;
            continue;
        }
        if (m.type == MSG_EF && is_eof) {                    /* end of file accepted */
            bar_draw(no, hf.count);
            finished = true;
            continue;
        }

        /* anything else is an error */
        bar_force(no - 1, hf.count);       /* show where it stopped */
        if (m.type == MSG_ACK) {
            report("Error: sent line %ld but the card acknowledged line %ld.\n", no, m.value);
        } else if (m.type == MSG_EF) {
            report("Error: the card reported end of file after line %ld of %ld.\n", no, hf.count);
        } else if (m.type == MSG_CLOSED) {
            report("Error: the card closed the connection after line %ld.\n", no);
        } else {
            char what[48];
            snprintf(what, sizeof what, "the reply to line %ld", no);
            status = report_unexpected(m, what, ACK_TIMEOUT_MS);
        }
        break;
    }

    free_hex(&hf);

    if (!finished) {
        abort_update(sock);
        return status;
    }

    bar_end();
    (void)send_all(sock, "EF", 2);   /* end marker, as the previous client sent it */
    close(sock);
    printf("Update finished: all lines written to app%d.\n", running == 1 ? 2 : 1);
    return EXIT_OK;
}
