/*
 * Userspace driver for the Fujitsu ScanSnap S1300 (USB 04c5:11ed).
 *
 * The scanner is an Epson engine with RAM-only firmware: on every power-up
 * it enumerates as a bootloader ("EPSON SCANNER") and the host must upload
 * 1300_0C26.nal (shipped with Fujitsu's ScanSnap Manager) before it can scan.
 *
 * Everything here talks to one bulk OUT (0x02) and one bulk IN (0x81)
 * endpoint. Commands are ESC (0x1b) + opcode, answered by a status byte
 * (0x06 ACK, 0x15 NAK) or a small reply. Opcodes, the calibration loop and the
 * per-resolution window tables come from the SANE epjitsu backend, which
 * calls the S300/S1300 family MODEL_S300. GPL-2.0-or-later.
 *
 * Raw image layout (both sides arrive interleaved in one pass):
 *   each scan line = 3 colour planes, plane_stride bytes apart, in B,R,G order;
 *   inside a plane pixel k occupies 3 bytes: [front, back, unused].
 * The back side comes out mirrored left to right, and starts 0.5 in earlier
 * in the stream than the front side.
 */
#include "s1300.h"
#include "s1300_tables.h"

#include <libusb.h>
#include <limits.h>
#include <mach-o/dyld.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define EP_OUT 0x02
#define EP_IN 0x81
#define CMD_TIMEOUT_MS 10000
#define DATA_TIMEOUT_MS 30000
#define FIRMWARE_OFFSET 0x100
#define FIRMWARE_LENGTH 0x10000
#define MAX_IMG_PASS 0x10000
#define ACK 0x06
#define NAK 0x15

/* geometry is tracked in 1/1200 inch, like SANE */
#define ADF_HEIGHT_PADDING 600 /* front side starts this far into the stream */
#define COARSE_OFFSET_TARGET 15
static const int coarse_gain_min[2] = {88, 88};
static const int coarse_gain_max[2] = {92, 92};
/* planes arrive as Blue, Red, Green */
static const float white_factor[3] = {1.0f, 0.93f, 0.98f};
static const int fine_gain_target[2] = {185, 150}; /* front, back */

#ifndef MIN
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#endif
#ifndef MAX
#define MAX(a, b) ((a) > (b) ? (a) : (b))
#endif
#define MAX3(a, b, c) MAX(MAX(a, b), c)

/* ------------------------------------------------------------------------ */
/* per-resolution settings (from SANE's settings[] for MODEL_S300) */

struct setting {
    int x_res, y_res, usb_power;
    int max_x, min_x, max_y, min_y; /* pixels at x_res / y_res */
    int line_stride;                /* bytes per raw line, both sides, all planes */
    int plane_stride;               /* bytes between colour planes */
    int plane_width;                /* pixels per plane */
    int block_height;               /* lines per transfer block */
    int cal_line_stride, cal_plane_stride, cal_plane_width;
    unsigned char *sw_coarsecal, *sw_finecal, *sw_sendcal, *head_cal1, *head_cal2, *sw_scan;
};

static const struct setting settings[] = {
    /* AC adapter */
    {150, 150, 0, 1296, 32, 2662, 32, 4256 * 3, 1480 * 3, 1296, 41, 8512 * 3, 2960 * 3, 2592,
     setWindowCoarseCal_S300_150, setWindowFineCal_S300_150, setWindowSendCal_S300_150,
     sendCal1Header_S300_150, sendCal2Header_S300_150, setWindowScan_S300_150},
    {225, 200, 0, 1944, 32, 3993, 32, 6144 * 3, 2100 * 3, 1944, 28, 8192 * 3, 2800 * 3, 2592,
     setWindowCoarseCal_S300_225, setWindowFineCal_S300_225, setWindowSendCal_S300_225,
     sendCal1Header_S300_225, sendCal2Header_S300_225, setWindowScan_S300_225},
    {300, 300, 0, 2592, 32, 5324, 32, 8192 * 3, 2800 * 3, 2592, 21, 8192 * 3, 2800 * 3, 2592,
     setWindowCoarseCal_S300_300, setWindowFineCal_S300_300, setWindowSendCal_S300_300,
     sendCal1Header_S300_300, sendCal2Header_S300_300, setWindowScan_S300_300},
    {600, 600, 0, 5184, 32, 10648, 32, 16064 * 3, 5440 * 3, 5184, 10, 16064 * 3, 5440 * 3, 5184,
     setWindowCoarseCal_S300_600, setWindowFineCal_S300_600, setWindowSendCal_S300_600,
     sendCal1Header_S300_600, sendCal2Header_S300_600, setWindowScan_S300_600},
    /* USB bus power */
    {150, 150, 1, 1296, 32, 2662, 32, 7216 * 3, 2960 * 3, 1296, 24, 14432 * 3, 5920 * 3, 2592,
     setWindowCoarseCal_S300_150_U, setWindowFineCal_S300_150_U, setWindowSendCal_S300_150_U,
     sendCal1Header_S300_150_U, sendCal2Header_S300_150_U, setWindowScan_S300_150_U},
    {225, 200, 1, 1944, 32, 3993, 32, 10584 * 3, 4320 * 3, 1944, 16, 14112 * 3, 5760 * 3, 2592,
     setWindowCoarseCal_S300_225_U, setWindowFineCal_S300_225_U, setWindowSendCal_S300_225_U,
     sendCal1Header_S300_225_U, sendCal2Header_S300_225_U, setWindowScan_S300_225_U},
    {300, 300, 1, 2592, 32, 5324, 32, 15872 * 3, 6640 * 3, 2592, 11, 15872 * 3, 6640 * 3, 2592,
     setWindowCoarseCal_S300_300_U, setWindowFineCal_S300_300_U, setWindowSendCal_S300_300_U,
     sendCal1Header_S300_300_U, sendCal2Header_S300_300_U, setWindowScan_S300_300_U},
    {600, 600, 1, 5184, 32, 10648, 32, 16064 * 3, 5440 * 3, 5184, 10, 16064 * 3, 5440 * 3, 5184,
     setWindowCoarseCal_S300_600, setWindowFineCal_S300_600, setWindowSendCal_S300_600,
     sendCal1Header_S300_600, sendCal2Header_S300_600, setWindowScan_S300_600},
};

#define PIX_TO_UNIT(px, dpi) ((int)((long)(px) * 1200 / (dpi)))
#define UNIT_TO_PIX(u, dpi) ((int)((long)(u) * (dpi) / 1200))

/* ------------------------------------------------------------------------ */

struct ss_device {
    libusb_context *ctx;
    libusb_device_handle *h;
    char vendor[9], model[25], version[5];
    int usb_power;

    /* batch state */
    int started;      /* calibrated, lamp on, scan window set */
    int began;        /* ss_begin ran: eject at ss_end */
    int no_wake;      /* scanner refused the vendor wake-up sequence */
    unsigned char last_coarse[28];   /* last coarse calibration sent */
    unsigned char *last_sendcal;     /* last per-pixel calibration sent */
    size_t last_sendcal_len;
    ss_scan_params p;
    const struct setting *set;
    int max_x, max_y; /* 1/1200 in */
    int page_width, page_height;
    int fullscan_height;     /* lines asked from the scanner per sheet */
    int front_skip;          /* stream lines before the front side starts */
    int back_skip;
    int blk_w;               /* pixels per side after horizontal scaling */
    int out_w, x_start;      /* output width and crop offset within blk_w */
    int out_max_h;           /* cap on output rows */
    unsigned char sw_scan[SET_WINDOW_LEN];
};

static int g_log_level = 1;

static double now_s(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

void ss_set_log_level(int level) { g_log_level = level; }

void ss_log(int level, const char *fmt, ...)
{
    if (level > g_log_level)
        return;
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "s1300: ");
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}

static void hexdump(int level, const char *what, const unsigned char *p, size_t n)
{
    if (level > g_log_level)
        return;
    char line[16 * 3 + 1];
    size_t shown = MIN(n, (size_t)64);
    for (size_t i = 0; i < shown; i += 16) {
        int o = 0;
        for (size_t j = i; j < MIN(i + 16, shown); j++)
            o += snprintf(line + o, sizeof line - o, "%02x ", p[j]);
        ss_log(level, "%s %03zx: %s%s", what, i, line, (i + 16 >= shown && n > shown) ? "..." : "");
    }
}

const char *ss_strerror(int err)
{
    switch (err) {
    case SS_OK: return "ok";
    case SS_ERR_NOT_FOUND: return "ScanSnap S1300 not found on USB";
    case SS_ERR_IO: return "USB I/O error";
    case SS_ERR_FIRMWARE: return "firmware file missing or upload failed";
    case SS_ERR_NO_PAPER: return "no paper in the feeder";
    case SS_ERR_NOMEM: return "out of memory";
    case SS_ERR_INVAL: return "invalid argument";
    case SS_ERR_BUSY: return "scanner is in use by another program";
    case SS_ERR_UNSUPPORTED: return "unsupported";
    default: return "unknown error";
    }
}

const char *ss_vendor(const ss_device *d) { return d->vendor; }
const char *ss_model(const ss_device *d) { return d->model; }
int ss_usb_powered(const ss_device *d) { return d->usb_power; }

/* ------------------------------------------------------------------------ */
/* USB transport */

static int usb_write(ss_device *d, const unsigned char *buf, size_t len, int timeout)
{
    size_t done = 0;
    while (done < len) {
        int chunk = (int)MIN(len - done, (size_t)0x40000), got = 0;
        int r = libusb_bulk_transfer(d->h, EP_OUT, (unsigned char *)buf + done, chunk, &got, timeout);
        if (r) {
            ss_log(1, "bulk write failed: %s", libusb_error_name(r));
            return SS_ERR_IO;
        }
        done += got;
    }
    hexdump(4, ">>", buf, len);
    return SS_OK;
}

/* One bulk IN transfer of up to `cap` bytes, cap a multiple of the 512-byte
 * packet size so the device can never overflow it. A short packet ends it. */
static int usb_read_bulk(ss_device *d, unsigned char *buf, size_t cap, size_t *got, int timeout)
{
    int n = 0, r = libusb_bulk_transfer(d->h, EP_IN, buf, (int)cap, &n, timeout);
    *got = n;
    if (r) {
        ss_log(1, "bulk read failed: %s", libusb_error_name(r));
        return SS_ERR_IO;
    }
    hexdump(4, "<<", buf, n);
    return SS_OK;
}

/* small command reply */
static int usb_read(ss_device *d, unsigned char *buf, size_t want, size_t *got, int timeout)
{
    unsigned char tmp[512];
    size_t n = 0;
    int r = usb_read_bulk(d, tmp, sizeof tmp, &n, timeout);
    if (r)
        return r;
    if (n > want)
        ss_log(3, "reply: %zu bytes, expected %zu", n, want);
    *got = MIN(n, want);
    memcpy(buf, tmp, *got);
    return SS_OK;
}

/* send cmd, then optional payload, then read optional reply */
static int do_cmd_t(ss_device *d, const unsigned char *cmd, size_t cmdlen,
                    const unsigned char *out, size_t outlen, unsigned char *in, size_t *inlen,
                    int reply_timeout)
{
    int r;
    if (cmd && cmdlen && (r = usb_write(d, cmd, cmdlen, CMD_TIMEOUT_MS)))
        return r;
    if (out && outlen && (r = usb_write(d, out, outlen, CMD_TIMEOUT_MS)))
        return r;
    if (in && inlen && *inlen) {
        size_t want = *inlen;
        memset(in, 0, want);
        if ((r = usb_read(d, in, want, inlen, reply_timeout)))
            return r;
    }
    return SS_OK;
}

static int do_cmd(ss_device *d, const unsigned char *cmd, size_t cmdlen,
                  const unsigned char *out, size_t outlen, unsigned char *in, size_t *inlen)
{
    return do_cmd_t(d, cmd, cmdlen, out, outlen, in, inlen, CMD_TIMEOUT_MS);
}

/* ESC op -> 1 status byte, expect ACK */
static int cmd_ack(ss_device *d, unsigned char op, const char *what)
{
    unsigned char cmd[2] = {0x1b, op}, st = 0;
    size_t n = 1;
    int r = do_cmd(d, cmd, 2, NULL, 0, &st, &n);
    if (r)
        return r;
    if (st != ACK) {
        ss_log(1, "%s: scanner answered %#04x to 1b %02x", what, st, op);
        return SS_ERR_IO;
    }
    return SS_OK;
}

/* payload -> 1 status byte, expect ACK */
static int payload_ack(ss_device *d, const unsigned char *hdr, size_t hdrlen,
                       const unsigned char *pay, size_t paylen, const char *what)
{
    unsigned char st = 0;
    size_t n = 1;
    int r = do_cmd(d, hdr, hdrlen, pay, paylen, &st, &n);
    if (r)
        return r;
    if (st != ACK) {
        ss_log(1, "%s: payload answered %#04x", what, st);
        return SS_ERR_IO;
    }
    return SS_OK;
}

/* ------------------------------------------------------------------------ */
/* Calibration results, kept per resolution table until the scanner loses
 * its firmware (power off). Re-sending them skips 1.5 to 2 s per batch. */

#define N_SETTINGS (sizeof settings / sizeof settings[0])
static struct {
    int valid;
    unsigned char coarse[28];
    unsigned char *sendcal;
    size_t len;
} g_cal[N_SETTINGS];

void ss_forget_calibration(void)
{
    for (size_t i = 0; i < N_SETTINGS; i++) {
        free(g_cal[i].sendcal);
        g_cal[i].sendcal = NULL;
        g_cal[i].valid = 0;
    }
}

/* ------------------------------------------------------------------------ */
/* simple commands */

static int get_stat(ss_device *d, unsigned char *stat)
{
    unsigned char cmd[2] = {0x1b, 0x03}, in[2];
    size_t n = 2;
    int r = do_cmd(d, cmd, 2, NULL, 0, in, &n);
    if (!r)
        *stat = in[0];
    return r;
}

static void trim(char *s)
{
    for (int i = (int)strlen(s) - 1; i >= 0 && (s[i] == ' ' || (unsigned char)s[i] == 0xff); i--)
        s[i] = 0;
}

static int get_ident(ss_device *d)
{
    unsigned char cmd[2] = {0x1b, 0x13}, in[0x20];
    size_t n = sizeof in;
    int r = do_cmd(d, cmd, 2, NULL, 0, in, &n);
    if (r)
        return r;
    memcpy(d->vendor, in, 8);
    d->vendor[8] = 0;
    memcpy(d->model, in + 8, 16);
    d->model[16] = 0;
    memcpy(d->version, in + 24, 4);
    d->version[4] = 0;
    trim(d->vendor);
    trim(d->model);
    trim(d->version);
    return SS_OK;
}

static int lamp(ss_device *d, unsigned char on)
{
    int r = cmd_ack(d, 0xd0, "lamp");
    if (r)
        return r;
    return payload_ack(d, &on, 1, NULL, 0, "lamp");
}

static int set_window(ss_device *d, const unsigned char *payload)
{
    int r = cmd_ack(d, 0xd1, "set_window");
    if (r)
        return r;
    return payload_ack(d, payload, SET_WINDOW_LEN, NULL, 0, "set_window");
}

/* ESC op, then one payload byte. Returns SS_OK, SS_ERR_UNSUPPORTED if the
 * scanner NAKs the command, or an I/O error. */
static int cmd_byte(ss_device *d, unsigned char op, unsigned char val)
{
    unsigned char cmd[2] = {0x1b, op}, st = 0;
    size_t n = 1;
    int r = do_cmd(d, cmd, 2, NULL, 0, &st, &n);
    if (r)
        return r;
    if (st != ACK)
        return SS_ERR_UNSUPPORTED;
    n = 1;
    st = 0;
    if ((r = do_cmd(d, &val, 1, NULL, 0, &st, &n)))
        return r;
    return st == ACK ? SS_OK : SS_ERR_UNSUPPORTED;
}

/* What Fujitsu's driver sends before feeding the first sheet of a batch:
 * lamp on and four settings, then a 2-byte query. On the S1300 this wakes
 * the scanner from power saving (the sensor byte's sleep bit clears). The
 * meaning of the individual settings is unknown; the values are the vendor's. */
static int vendor_wake(ss_device *d)
{
    static const unsigned char seq[][2] = {{0xb2, 0x01}, {0xb3, 0x03}, {0xb4, 0x88}, {0xb0, 0x00}};
    if (d->no_wake)
        return SS_OK;
    int r = lamp(d, 1);
    if (r)
        return r;
    for (size_t i = 0; i < sizeof seq / sizeof seq[0]; i++) {
        r = cmd_byte(d, seq[i][0], seq[i][1]);
        if (r == SS_ERR_UNSUPPORTED) {
            ss_log(2, "scanner refused wake-up command %02x, skipping the sequence", seq[i][0]);
            d->no_wake = 1;
            return SS_OK;
        }
        if (r)
            return r;
    }
    unsigned char cmd[2] = {0x1b, 0xb5}, st = 0, val[2] = {0, 0};
    size_t n = 1;
    if (!(r = do_cmd(d, cmd, 2, NULL, 0, &st, &n)) && st == ACK) {
        n = 2;
        r = usb_read(d, val, 2, &n, CMD_TIMEOUT_MS);
        ss_log(3, "wake-up query b5: %02x %02x", val[0], val[1]);
    }
    return r;
}

int ss_read_info(ss_device *d, unsigned char out[256])
{
    unsigned char cmd[2] = {0x1b, 0x24};
    size_t n = 256;
    int r = do_cmd(d, cmd, 2, NULL, 0, out, &n);
    if (r)
        return r;
    return n == 256 ? SS_OK : SS_ERR_UNSUPPORTED;
}

int ss_get_hw_status(ss_device *d, ss_hw_status *st)
{
    unsigned char cmd[2] = {0x1b, 0x33}, pay[4];
    size_t n = 0;
    /* right after a sheet the scanner NAKs this while it finishes ejecting */
    for (int tries = 0; tries < 10; tries++) {
        n = sizeof pay;
        int r = do_cmd(d, cmd, 2, NULL, 0, pay, &n);
        if (r)
            return r;
        if (n >= 2)
            break;
        ss_log(3, "hw status: busy (%#04x), retrying", pay[0]);
        usleep(100 * 1000);
    }
    if (n < 2)
        return SS_ERR_IO;
    memset(st, 0, sizeof *st);
    st->paper_at_top = (pay[0] >> 7) & 1;
    st->paper_in_hopper = !((pay[0] >> 6) & 1);
    st->cover_open = (pay[0] >> 5) & 1;
    st->power_save = (pay[1] >> 7) & 1;
    st->button = pay[1] & 1;
    return SS_OK;
}

/* Pull a sheet into the feeder: 1 = ingest, 0 = eject.
 * The first ingest attempt often moves the sheet without reaching the
 * feed sensor and answers NAK, so retry like the vendor driver does.
 * Each attempt can run the motor for several seconds, and over 10 s when
 * the scanner is waking from power saving. */
#define FEED_TIMEOUT_MS 30000
static int object_position(ss_device *d, int ingest)
{
    int tries = ingest ? 5 : 1, r = SS_ERR_IO;
    while (tries--) {
        unsigned char cmd[2] = {0x1b, 0xd4}, st = 0, pay = (unsigned char)ingest;
        size_t n = 1;
        if ((r = do_cmd(d, cmd, 2, NULL, 0, &st, &n)))
            return r;
        if (st != ACK) {
            ss_log(3, "object_position: cmd status %#04x", st);
            r = SS_ERR_IO;
            continue;
        }
        n = 1;
        if ((r = do_cmd_t(d, &pay, 1, NULL, 0, &st, &n, FEED_TIMEOUT_MS)))
            return r;
        if (st == ACK)
            return SS_OK;
        if (st == NAK || st == 0) {
            ss_log(3, "object_position: feed attempt answered %#04x", st);
            r = SS_ERR_NO_PAPER;
            continue;
        }
        ss_log(1, "object_position: payload status %#04x", st);
        return SS_ERR_IO;
    }
    return r;
}

/* ------------------------------------------------------------------------ */
/* firmware */

const char *ss_find_firmware(void)
{
    static char path[1024];
    const char *env = getenv("SCANSNAP_FIRMWARE");
    const char *home = getenv("HOME");
    const char *fixed[] = {
        "/Library/Application Support/ScanSnap S1300/1300_0C26.nal",
        "/usr/local/share/scansnap/1300_0C26.nal",
        "/opt/homebrew/share/scansnap/1300_0C26.nal",
        "/Applications/ScanSnap/ScanSnap Manager.app/Contents/Resources/Firmware/1300_0C26.nal",
        "/Applications/ScanSnap/Sub/SSMagAdjust.app/Contents/Resources/Firmware/1300_0C26.nal",
        NULL,
    };
    struct stat sb;
    if (env && !stat(env, &sb))
        return env;
    /* next to the program: dist folder, the project's firmware/ dir for
     * build/scansnap, or Contents/Resources inside the app bundle */
    char exe[1024], real[1024];
    uint32_t len = sizeof exe;
    if (!_NSGetExecutablePath(exe, &len) && realpath(exe, real)) {
        char *slash = strrchr(real, '/');
        if (slash) {
            *slash = 0;
            const char *rel[] = {"", "/../firmware", "/../Resources", "/../../firmware", NULL};
            for (int i = 0; rel[i]; i++) {
                snprintf(path, sizeof path, "%s%s/1300_0C26.nal", real, rel[i]);
                if (!stat(path, &sb))
                    return path;
            }
        }
    }
    if (home) {
        snprintf(path, sizeof path, "%s/Library/Application Support/ScanSnap S1300/1300_0C26.nal", home);
        if (!stat(path, &sb))
            return path;
    }
    for (int i = 0; fixed[i]; i++)
        if (!stat(fixed[i], &sb))
            return fixed[i];
    return NULL;
}

static int load_fw(ss_device *d, const char *path)
{
    unsigned char stat = 0;
    int r = get_stat(d, &stat);
    if (r)
        return r;
    if (stat & 0x10) {
        ss_log(2, "firmware already running (status %#04x)", stat);
        return SS_OK;
    }
    if (!path)
        path = ss_find_firmware();
    if (!path) {
        ss_log(1, "scanner needs firmware 1300_0C26.nal and none was found; set SCANSNAP_FIRMWARE");
        return SS_ERR_FIRMWARE;
    }
    FILE *f = fopen(path, "rb");
    if (!f) {
        ss_log(1, "cannot open firmware %s", path);
        return SS_ERR_FIRMWARE;
    }
    unsigned char *fw = malloc(FIRMWARE_LENGTH);
    size_t n = 0;
    if (fw && !fseek(f, FIRMWARE_OFFSET, SEEK_SET))
        n = fread(fw, 1, FIRMWARE_LENGTH, f);
    fclose(f);
    if (!fw || n != FIRMWARE_LENGTH) {
        ss_log(1, "firmware %s has the wrong size", path);
        free(fw);
        return SS_ERR_FIRMWARE;
    }
    ss_log(2, "uploading firmware %s", path);
    ss_forget_calibration(); /* the scanner was switched off */

    unsigned char cmd[4], st;
    size_t sl;
    /* 1b 06: start upload */
    if ((r = cmd_ack(d, 0x06, "fw start")))
        goto out;
    /* 01 00 01 00 + 64 KiB image, no reply */
    cmd[0] = 0x01; cmd[1] = 0x00; cmd[2] = 0x01; cmd[3] = 0x00;
    if ((r = do_cmd(d, cmd, 4, fw, FIRMWARE_LENGTH, NULL, NULL)))
        goto out;
    /* one-byte checksum, expect ACK */
    cmd[0] = 0;
    for (int i = 0; i < FIRMWARE_LENGTH; i++)
        cmd[0] += fw[i];
    sl = 1;
    st = 0;
    if ((r = do_cmd(d, cmd, 1, NULL, 0, &st, &sl)))
        goto out;
    if (st != ACK) {
        ss_log(1, "firmware checksum rejected (%#04x)", st);
        r = SS_ERR_FIRMWARE;
        goto out;
    }
    /* 1b 16 + 0x80: reinit into the new firmware */
    if ((r = cmd_ack(d, 0x16, "fw reinit")))
        goto out;
    cmd[0] = 0x80;
    if ((r = payload_ack(d, cmd, 1, NULL, 0, "fw reinit")))
        goto out;
    if ((r = get_stat(d, &stat)))
        goto out;
    if (!(stat & 0x10)) {
        ss_log(1, "firmware did not start (status %#04x)", stat);
        r = SS_ERR_FIRMWARE;
    }
out:
    free(fw);
    return r;
}

/* ------------------------------------------------------------------------ */
/* open / close */

int ss_present(void)
{
    libusb_context *ctx = NULL;
    if (libusb_init(&ctx))
        return 0;
    libusb_device **list;
    ssize_t n = libusb_get_device_list(ctx, &list);
    int found = 0;
    for (ssize_t i = 0; i < n && !found; i++) {
        struct libusb_device_descriptor dd;
        if (!libusb_get_device_descriptor(list[i], &dd) && dd.idVendor == S1300_VID && dd.idProduct == S1300_PID)
            found = 1;
    }
    if (n >= 0)
        libusb_free_device_list(list, 1);
    libusb_exit(ctx);
    return found;
}

int ss_open(ss_device **out, const char *firmware_path)
{
    *out = NULL;
    ss_device *d = calloc(1, sizeof *d);
    if (!d)
        return SS_ERR_NOMEM;
    if (libusb_init(&d->ctx)) {
        free(d);
        return SS_ERR_IO;
    }
    d->h = libusb_open_device_with_vid_pid(d->ctx, S1300_VID, S1300_PID);
    if (!d->h) {
        libusb_exit(d->ctx);
        free(d);
        return SS_ERR_NOT_FOUND;
    }
    int cfg = 0, r;
    libusb_get_configuration(d->h, &cfg);
    if (cfg != 1 && (r = libusb_set_configuration(d->h, 1)))
        ss_log(2, "set_configuration: %s", libusb_error_name(r));
    if ((r = libusb_claim_interface(d->h, 0))) {
        ss_log(r == LIBUSB_ERROR_ACCESS || r == LIBUSB_ERROR_BUSY ? 2 : 1, "claim_interface: %s",
               libusb_error_name(r));
        libusb_close(d->h);
        libusb_exit(d->ctx);
        free(d);
        return r == LIBUSB_ERROR_BUSY || r == LIBUSB_ERROR_ACCESS ? SS_ERR_BUSY : SS_ERR_IO;
    }
    /* A previous session that died mid-command can leave the data toggles
     * out of step (the scanner then ignores every write) and a reply
     * waiting in the IN pipe. Reset both pipes and drain. */
    libusb_clear_halt(d->h, EP_OUT);
    libusb_clear_halt(d->h, EP_IN);
    {
        unsigned char junk[512];
        int got = 0;
        while (!libusb_bulk_transfer(d->h, EP_IN, junk, sizeof junk, &got, 50) && got)
            ss_log(3, "drained %d stale bytes", got);
    }
    if ((r = load_fw(d, firmware_path)) || (r = get_ident(d))) {
        ss_close(d);
        return r;
    }
    unsigned char stat = 0;
    if ((r = get_stat(d, &stat))) {
        ss_close(d);
        return r;
    }
    d->usb_power = stat & 0x01;
    if (cmd_byte(d, 0xe1, 0x01) == SS_ERR_UNSUPPORTED) /* vendor sends this on connect */
        ss_log(3, "scanner refused e1");
    ss_log(2, "found %s %s %s, status %#04x, %s power", d->vendor, d->model, d->version, stat,
           d->usb_power ? "USB" : "AC");
    if (!strstr(d->model, "S1300") && !strstr(d->model, "S300"))
        ss_log(1, "unexpected model '%s', continuing as S1300", d->model);
    *out = d;
    return SS_OK;
}

void ss_close(ss_device *d)
{
    if (!d)
        return;
    if (d->h) {
        if (d->started)
            ss_end(d);
        libusb_release_interface(d->h, 0);
        libusb_close(d->h);
    }
    if (d->ctx)
        libusb_exit(d->ctx);
    free(d->last_sendcal);
    free(d);
}

/* ------------------------------------------------------------------------ */
/* raw data */

/* Read one block of `total` image bytes followed by an 8-byte trailer.
 * dst must have at least total + 520 bytes (reads are packet-rounded). */
static int read_block(ss_device *d, unsigned char *dst, size_t total)
{
    size_t want = total + 8, rx = 0;
    while (rx < want) {
        size_t ask = MIN((size_t)MAX_IMG_PASS, want - rx), got = 0;
        ask = (ask + 511) & ~(size_t)511;
        int r = usb_read_bulk(d, dst + rx, ask, &got, DATA_TIMEOUT_MS);
        if (r)
            return r;
        if (!got) {
            ss_log(1, "read_block: zero-length read at %zu/%zu", rx, want);
            return SS_ERR_IO;
        }
        rx += got;
    }
    if (rx > want)
        ss_log(3, "read_block: %zu extra bytes", rx - want);
    return SS_OK;
}

/* Unpack `rows` raw lines into per-side packed pixels (plane order kept:
 * B,R,G), scaling horizontally from in_xres to out_xres by averaging.
 * Side s, row j lands at out + s*side_stride + j*out_w*3. */
static void descramble(const unsigned char *raw, int rows, int line_stride, int plane_stride,
                       int plane_width, int in_xres, int out_xres, int out_w,
                       unsigned char *out, size_t side_stride)
{
    for (int s = 0; s < 2; s++) {
        for (int j = 0; j < rows; j++) {
            const unsigned char *row = raw + (size_t)j * line_stride;
            unsigned char *p = out + s * side_stride + (size_t)j * out_w * 3;
            unsigned char *end = p + (size_t)out_w * 3;
            int curr = 0, a = 0, b = 0, c = 0, ppc = 0;
            for (int k = 0; k <= plane_width; k++) {
                int col = (int)((long)k * out_xres / in_xres);
                if (ppc && curr != col) {
                    if (p < end) {
                        *p++ = a / ppc;
                        *p++ = b / ppc;
                        *p++ = c / ppc;
                    }
                    a = b = c = ppc = 0;
                    curr = col;
                }
                if (k == plane_width || col >= out_w)
                    break;
                a += row[k * 3 + s];
                b += row[plane_stride + k * 3 + s];
                c += row[2 * plane_stride + k * 3 + s];
                ppc++;
            }
            while (p < end) /* never expected, keeps rows aligned */
                *p++ = 0;
        }
    }
}

/* Capture `lines` calibration lines (d2) into img: [2 sides][lines][cpw*3]. */
static int cal_capture(ss_device *d, int lines, unsigned char *raw, unsigned char *img)
{
    const struct setting *s = d->set;
    int r = cmd_ack(d, 0xd2, "cal scan");
    if (r)
        return r;
    if ((r = read_block(d, raw, (size_t)s->cal_line_stride * lines)))
        return r;
    descramble(raw, lines, s->cal_line_stride, s->cal_plane_stride, s->cal_plane_width,
               s->x_res, s->x_res, s->cal_plane_width, img, (size_t)lines * s->cal_plane_width * 3);
    return SS_OK;
}

/* ------------------------------------------------------------------------ */
/* calibration */

static int coarsecal_send(ss_device *d, unsigned char *pay)
{
    int r = cmd_ack(d, 0xc6, "coarse cal");
    if (r)
        return r;
    if (!(r = payload_ack(d, pay, 28, NULL, 0, "coarse cal")))
        memcpy(d->last_coarse, pay, 28);
    return r;
}

/* Coarse analog offset (lamp off) and gain (lamp on), bisection per side. */
static int coarsecal(ss_device *d, unsigned char *raw)
{
    const struct setting *s = d->set;
    int w = s->cal_plane_width, wb = w * 3;
    unsigned char pay[28];
    memcpy(pay, coarseCalData_S300, sizeof pay);
    unsigned char *img = calloc(2, wb);
    if (!img)
        return SS_ERR_NOMEM;
    int r;
    if ((r = set_window(d, s->sw_coarsecal)))
        goto out;

    /* dark: lamp off, aim for an average of COARSE_OFFSET_TARGET */
    if ((r = lamp(d, 0)))
        goto out;
    int param[2] = {63, 63}, lo[2] = {-64, -64}, hi[2] = {63, 63}, good[2] = {0, 0};
    for (int tries = 8; tries > 0; tries--) {
        pay[5] = (unsigned char)param[0];
        pay[7] = (unsigned char)param[1];
        if ((r = coarsecal_send(d, pay)) || (r = cal_capture(d, 1, raw, img)))
            goto out;
        for (int j = 0; j < 2; j++) {
            long sum = 0;
            for (int x = 0; x < wb; x++)
                sum += img[j * wb + x];
            int avg = (int)(sum / wb);
            ss_log(3, "coarse dark side %d: param %d avg %d", j, param[j], avg);
            if (good[j])
                continue;
            if (avg > COARSE_OFFSET_TARGET) {
                hi[j] = param[j];
                param[j] = (lo[j] + hi[j]) / 2;
            } else if (avg < COARSE_OFFSET_TARGET) {
                lo[j] = param[j];
                param[j] = (lo[j] + hi[j]) / 2;
            } else
                good[j] = 1;
        }
        if (good[0] && good[1])
            break;
    }

    /* light: lamp on, raise gain until the brightest channel averages 88..92
     * with fewer than 1% of pixels clipped */
    if ((r = lamp(d, 1)))
        goto out;
    param[0] = pay[11];
    param[1] = pay[13];
    lo[0] = lo[1] = 0;
    hi[0] = hi[1] = 63;
    good[0] = good[1] = 0;
    for (int tries = 8; tries > 0; tries--) {
        if ((r = coarsecal_send(d, pay)) || (r = cal_capture(d, 1, raw, img)))
            goto out;
        for (int j = 0; j < 2; j++) {
            double cavg[3] = {0, 0, 0};
            int hicount[3] = {0, 0, 0};
            for (int x = 0; x < w; x++)
                for (int k = 0; k < 3; k++) {
                    int v = img[j * wb + x * 3 + k];
                    cavg[k] += v;
                    hicount[k] += v == 255;
                }
            for (int k = 0; k < 3; k++)
                cavg[k] = (double)(int)(cavg[k] * white_factor[k]);
            int avg = (int)(MAX3(cavg[0], cavg[1], cavg[2]) / w);
            int clip = MAX3(hicount[0] * 1000 / w, hicount[1] * 1000 / w, hicount[2] * 1000 / w);
            ss_log(3, "coarse light side %d: param %d avg %d clip %d/1000", j, param[j], avg, clip);
            if (good[j])
                continue;
            if (clip > 9 || avg > coarse_gain_max[j]) {
                hi[j] = param[j];
                param[j] = (lo[j] + hi[j]) / 2;
            } else if (avg < coarse_gain_min[j]) {
                lo[j] = param[j];
                param[j] = (lo[j] + hi[j]) / 2;
            } else
                good[j] = 1;
        }
        if (good[0] && good[1])
            break;
        pay[11] = (unsigned char)param[0];
        pay[13] = (unsigned char)param[1];
    }
out:
    free(img);
    return r;
}

/* sendcal: [2 sides][cpw][3 colours][offset, gain] -> scanner raw layout */
static int finecal_send(ss_device *d, const unsigned char *sendcal, unsigned char *calraw)
{
    const struct setting *s = d->set;
    size_t ls = (size_t)s->cal_line_stride * 2, ps = (size_t)s->cal_plane_stride * 2;
    const unsigned char *in = sendcal;
    memset(calraw, 0, ls);
    for (int i = 0; i < 2; i++)
        for (int j = 0; j < s->cal_plane_width; j++)
            for (int k = 0; k < 3; k++) {
                unsigned char *o = calraw + k * ps + j * 6 + i * 2;
                o[0] = *in++; /* dark offset */
                o[1] = *in++; /* gain */
            }
    int r;
    if ((r = set_window(d, s->sw_sendcal)))
        return r;
    if ((r = cmd_ack(d, 0xc3, "fine cal 1")) ||
        (r = payload_ack(d, s->head_cal1, 14, calraw, ls, "fine cal 1")))
        return r;
    if ((r = cmd_ack(d, 0xc4, "fine cal 2")) ||
        (r = payload_ack(d, s->head_cal2, 7, calraw, ls, "fine cal 2")))
        return r;
    size_t len = (size_t)2 * s->cal_plane_width * 3 * 2;
    if (d->last_sendcal_len != len) {
        free(d->last_sendcal);
        d->last_sendcal = malloc(len);
        d->last_sendcal_len = d->last_sendcal ? len : 0;
    }
    if (d->last_sendcal)
        memcpy(d->last_sendcal, sendcal, len);
    return SS_OK;
}

/* capture 16 lines, average them; result: [2 sides][cpw*3] at the start of img */
static int finecal_line(ss_device *d, unsigned char *raw, unsigned char *img)
{
    const struct setting *s = d->set;
    int wb = s->cal_plane_width * 3, r;
    if ((r = set_window(d, s->sw_finecal)) || (r = cal_capture(d, 16, raw, img)))
        return r;
    for (int i = 0; i < 2; i++) {
        unsigned char *lines = img + (size_t)i * wb * 16, *avg = img + (size_t)i * wb;
        for (int j = 0; j < wb; j++) {
            int t = 0;
            for (int k = 0; k < 16; k++)
                t += lines[j + k * wb];
            avg[j] = (unsigned char)((t + 8) / 16);
        }
    }
    return SS_OK;
}

static float round2(float x) { return (float)(x >= 0 ? (int)(x + 0.5f) : (int)(x - 0.5f)); }

/* Per-pixel gain so every column of the sensor reads the same white. */
static int finecal(ss_device *d, unsigned char *raw)
{
    const struct setting *s = d->set;
    int w = s->cal_plane_width, n = 2 * w * 3; /* entries: side, pixel, colour */
    unsigned char *sendcal = malloc((size_t)n * 2);
    unsigned char *calraw = malloc((size_t)s->cal_line_stride * 2);
    unsigned char *dark = malloc((size_t)w * 3 * 16 * 2);
    unsigned char *light = malloc((size_t)w * 3 * 16 * 2);
    float *slope = malloc(sizeof(float) * n), *lasterr = calloc(n, sizeof(float));
    int r = SS_ERR_NOMEM;
    if (!sendcal || !calraw || !dark || !light || !slope || !lasterr)
        goto out;

    for (int i = 0; i < n; i++) {
        sendcal[i * 2] = 0;
        sendcal[i * 2 + 1] = 0xff;
    }
    if ((r = finecal_send(d, sendcal, calraw)) || (r = lamp(d, 1)) || (r = finecal_line(d, raw, dark)))
        goto out;
    for (int i = 0; i < n; i++) {
        sendcal[i * 2] = 0;
        sendcal[i * 2 + 1] = 0xbf;
    }
    if ((r = finecal_send(d, sendcal, calraw)) || (r = finecal_line(d, raw, light)))
        goto out;

    const int gain_delta = 0xff - 0xbf;
    for (int i = 0; i < n; i++) {
        int vd = light[i] - dark[i];
        slope[i] = vd < gain_delta ? -1.0f : (float)-gain_delta / vd;
    }
    for (int tries = 8; tries > 0; tries--) {
        float avg[2][3] = {{0}}, var[2][3] = {{0}};
        int idx = 0, pegs = 0;
        for (int i = 0; i < 2; i++)
            for (int j = 0; j < w; j++)
                for (int k = 0; k < 3; k++, idx++) {
                    int v = light[idx];
                    float err = fine_gain_target[i] * white_factor[k] - v;
                    if (err * lasterr[idx] < 0)
                        slope[idx] *= 0.75f;
                    lasterr[idx] = err;
                    int g = sendcal[idx * 2 + 1] + (int)round2(err * slope[idx]);
                    if (g < 0 || g > 0xff)
                        pegs++;
                    sendcal[idx * 2 + 1] = (unsigned char)MAX(0, MIN(0xff, g));
                    avg[i][k] += err;
                    var[i][k] += err * err;
                }
        int good = 1;
        for (int i = 0; i < 2; i++)
            for (int k = 0; k < 3; k++) {
                float sum = avg[i][k], sum2 = var[i][k];
                avg[i][k] = sum / w;
                var[i][k] = (sum2 - sum * sum / w) / w;
                if (fabsf(avg[i][k]) > 1.0f || var[i][k] > 3.0f)
                    good = 0;
            }
        ss_log(3, "fine cal: err front (%.1f %.1f %.1f) back (%.1f %.1f %.1f) var front (%.1f %.1f %.1f) back (%.1f %.1f %.1f) pegged %d",
               avg[0][0], avg[0][1], avg[0][2], avg[1][0], avg[1][1], avg[1][2],
               var[0][0], var[0][1], var[0][2], var[1][0], var[1][1], var[1][2], pegs);
        if (good)
            break;
        if ((r = finecal_send(d, sendcal, calraw)) || (r = finecal_line(d, raw, light)))
            goto out;
    }
    r = SS_OK;
out:
    free(sendcal);
    free(calraw);
    free(dark);
    free(light);
    free(slope);
    free(lasterr);
    return r;
}

/* 12-bit -> 12-bit tone table, the same for all three colours: brightness
 * and contrast as a straight line (SANE's mapping), then optionally the sRGB
 * curve. The sensor's values are linear in light with black lifted to about
 * 15/255 by the offset calibration; doing the curve here, before the scanner
 * reduces to 8 bits, keeps 16 times more shadow levels than doing it after. */
static int send_lut(ss_device *d, int brightness, int contrast, int tone)
{
    const size_t len = 0x6000;
    const int width = (int)(len / 6), height = width;
    unsigned char *out = malloc(len);
    if (!out)
        return SS_ERR_NOMEM;
    double slope = tan(((double)contrast + 127) / 254 * M_PI / 2);
    double offset = height / 2.0 - slope * width / 2.0;
    double b = ((double)brightness / 127) * (slope * (width - 1) + offset);
    const double black = 15.0 / 255 * (height - 1), white = 240.0 / 255 * (height - 1);
    for (int i = 0; i < width; i++) {
        int j = (int)(slope * i + offset + b);
        j = MAX(j, 0);
        j = MIN(j, height - 1);
        if (tone == SS_TONE_SRGB) {
            double l = (j - black) / (white - black);
            l = l < 0 ? 0 : l > 1 ? 1 : l;
            double v = l <= 0.0031308 ? 12.92 * l : 1.055 * pow(l, 1 / 2.4) - 0.055;
            j = (int)(v * (height - 1) + 0.5);
        }
        for (int t = 0; t < 3; t++) {
            out[t * width * 2 + i * 2] = j & 0xff;
            out[t * width * 2 + i * 2 + 1] = (j >> 8) & 0x0f;
        }
    }
    int r = cmd_ack(d, 0xc5, "lut");
    if (!r)
        r = payload_ack(d, out, len, NULL, 0, "lut");
    free(out);
    return r;
}

/* ------------------------------------------------------------------------ */
/* batch / sheet */

int ss_begin(ss_device *d, const ss_scan_params *p)
{
    if (d->started)
        ss_end(d);
    d->p = *p;
    if (d->p.dpi <= 0)
        d->p.dpi = 300;
    if (d->p.dpi < 50 || d->p.dpi > 600)
        return SS_ERR_INVAL;
    d->p.brightness = MAX(-127, MIN(127, d->p.brightness));
    d->p.contrast = MAX(-127, MIN(127, d->p.contrast));

    const struct setting *s = NULL;
    for (size_t i = 0; i < sizeof settings / sizeof settings[0]; i++)
        if (settings[i].usb_power == d->usb_power && settings[i].x_res >= d->p.dpi && settings[i].y_res >= d->p.dpi) {
            s = &settings[i];
            break;
        }
    if (!s)
        return SS_ERR_INVAL;
    d->set = s;
    d->max_x = PIX_TO_UNIT(s->max_x, s->x_res);
    d->max_y = PIX_TO_UNIT(s->max_y, s->y_res);
    int min_x = PIX_TO_UNIT(s->min_x, s->x_res), min_y = PIX_TO_UNIT(s->min_y, s->y_res);

    d->page_width = d->p.page_width > 0 ? d->p.page_width : d->max_x;
    d->page_width = MAX(min_x, MIN(d->max_x, d->page_width));
    d->page_height = d->p.page_height;
    if (d->page_height > 0)
        d->page_height = MAX(min_y, MIN(d->page_height, d->max_y - ADF_HEIGHT_PADDING));

    if (d->page_height > 0)
        d->fullscan_height = UNIT_TO_PIX(d->page_height + ADF_HEIGHT_PADDING, s->y_res);
    else
        d->fullscan_height = UNIT_TO_PIX(d->max_y, s->y_res);
    d->front_skip = UNIT_TO_PIX(ADF_HEIGHT_PADDING, s->y_res);
    d->back_skip = 0;

    d->blk_w = (int)((long)s->max_x * d->p.dpi / s->x_res);
    d->out_w = UNIT_TO_PIX(d->page_width, d->p.dpi);
    d->out_w = MIN(d->out_w, d->blk_w);
    d->x_start = (d->blk_w - d->out_w) / 2;
    d->out_max_h = d->page_height > 0 ? UNIT_TO_PIX(d->page_height, d->p.dpi) : UNIT_TO_PIX(d->max_y, d->p.dpi);

    memcpy(d->sw_scan, s->sw_scan, SET_WINDOW_LEN);
    set_SW_ypix(d->sw_scan, d->fullscan_height);
    ss_log(2, "batch: %d dpi (hw %dx%d, %s power), %s, page %.2fx%s in, %d lines/sheet",
           d->p.dpi, s->x_res, s->y_res, d->usb_power ? "USB" : "AC", d->p.duplex ? "duplex" : "simplex",
           d->page_width / 1200.0, d->page_height ? "fixed" : "auto", d->fullscan_height);
    return SS_OK;
}

static int calibrate_and_arm(ss_device *d, int allow_cached)
{
    const struct setting *s = d->set;
    size_t idx = (size_t)(s - settings);
    unsigned char *raw = malloc((size_t)s->cal_line_stride * 16 + 1024);
    unsigned char *calraw = malloc((size_t)s->cal_line_stride * 2);
    int r = SS_ERR_NOMEM;
    if (!raw || !calraw)
        goto out;
    double t0 = now_s();
    if (allow_cached && g_cal[idx].valid) {
        /* same settings since power-on: re-send the earlier result */
        if ((r = set_window(d, s->sw_coarsecal)) || (r = coarsecal_send(d, g_cal[idx].coarse)) ||
            (r = finecal_send(d, g_cal[idx].sendcal, calraw)))
            goto out;
        ss_log(2, "re-used calibration in %.1fs", now_s() - t0);
    } else {
        ss_log(2, "calibrating");
        /* measure through a neutral tone table, whatever an earlier batch loaded */
        if ((r = send_lut(d, 0, 0, SS_TONE_LINEAR)) || (r = coarsecal(d, raw)) || (r = finecal(d, raw)))
            goto out;
        if (d->last_sendcal) {
            free(g_cal[idx].sendcal);
            g_cal[idx].sendcal = malloc(d->last_sendcal_len);
            if (g_cal[idx].sendcal) {
                memcpy(g_cal[idx].sendcal, d->last_sendcal, d->last_sendcal_len);
                memcpy(g_cal[idx].coarse, d->last_coarse, 28);
                g_cal[idx].len = d->last_sendcal_len;
                g_cal[idx].valid = 1;
            }
        }
        ss_log(2, "calibrated in %.1fs", now_s() - t0);
    }
    if (!(r = send_lut(d, d->p.brightness, d->p.contrast, d->p.tone)) && !(r = lamp(d, 1)))
        r = set_window(d, d->sw_scan);
out:
    free(raw);
    free(calraw);
    return r;
}

static int page_reserve(ss_page *pg, int rows)
{
    uint8_t *n = realloc(pg->rgb, (size_t)rows * pg->stride);
    if (!n)
        return SS_ERR_NOMEM;
    pg->rgb = n;
    return SS_OK;
}

/* copy rows of one side from the descrambled block into the page,
 * reordering B,R,G -> R,G,B, mirroring the back side, scaling vertically */
static int copy_rows(ss_device *d, int side, const unsigned char *blk, int rows, int first_row,
                     ss_page *pg, int *last_out, int *cap_rows)
{
    int skip = side ? d->back_skip : d->front_skip;
    for (int i = 0; i < rows; i++) {
        int in_row = first_row + i;
        if (in_row < skip)
            continue;
        int out_row = (int)((long)(in_row - skip) * d->p.dpi / d->set->y_res);
        if (out_row >= d->out_max_h)
            break;
        if (out_row <= *last_out)
            continue;
        *last_out = out_row;
        if (out_row >= *cap_rows) {
            int nc = MAX(out_row + 1, *cap_rows * 2);
            nc = MIN(nc, d->out_max_h);
            if (page_reserve(pg, nc))
                return SS_ERR_NOMEM;
            *cap_rows = nc;
        }
        const unsigned char *in = blk + (size_t)i * d->blk_w * 3 + (size_t)d->x_start * 3;
        unsigned char *o = pg->rgb + (size_t)out_row * pg->stride;
        if (side) {
            in += (size_t)(d->out_w - 1) * 3;
            for (int j = 0; j < d->out_w; j++, in -= 3) {
                *o++ = in[1];
                *o++ = in[2];
                *o++ = in[0];
            }
        } else {
            for (int j = 0; j < d->out_w; j++, in += 3) {
                *o++ = in[1];
                *o++ = in[2];
                *o++ = in[0];
            }
        }
        pg->height = out_row + 1;
    }
    return SS_OK;
}

int ss_scan_sheet(ss_device *d, ss_page *front, ss_page *back)
{
    if (!d->set)
        return SS_ERR_INVAL;
    const struct setting *s = d->set;
    ss_hw_status hw;
    int r;
    memset(front, 0, sizeof *front);
    if (back)
        memset(back, 0, sizeof *back);

    /* the firmware wants a status read before ingest. Between sheets of a
     * batch it also tells us the feeder is empty without a slow failed feed;
     * the first sheet is always attempted since the sensor can miss a sheet
     * that is already part-way in. */
    if (!ss_get_hw_status(d, &hw) && d->started && !hw.paper_in_hopper && !hw.paper_at_top)
        return SS_ERR_NO_PAPER;
    if (!d->started && (r = vendor_wake(d)))
        return r;
    double t0 = now_s();
    d->began = 1;
    if ((r = object_position(d, 1)))
        return r;
    ss_log(2, "fed sheet in %.1fs", now_s() - t0);
    if (!d->started) {
        if ((r = calibrate_and_arm(d, 1)))
            return r;
        d->started = 1;
    }
    if ((r = cmd_ack(d, 0xd6, "scan")))
        return r;

    ss_page *pages[2] = {front, d->p.duplex ? back : NULL};
    int last_out[2] = {-1, -1}, cap[2] = {0, 0};
    for (int i = 0; i < 2; i++)
        if (pages[i]) {
            pages[i]->width = d->out_w;
            pages[i]->dpi = d->p.dpi;
            pages[i]->stride = (size_t)d->out_w * 3;
        }

    size_t ls = s->line_stride;
    size_t total = ls * d->fullscan_height, rx = 0;
    size_t side_stride = (size_t)s->block_height * d->blk_w * 3;
    unsigned char *raw = malloc(ls * s->block_height + 1024);
    unsigned char *blk = malloc(side_stride * 2);
    int row = 0;
    r = SS_ERR_NOMEM;
    if (!raw || !blk)
        goto out;

    while (rx < total) {
        size_t bytes = MIN(total - rx, ls * s->block_height);
        int rows = (int)(bytes / ls);
        unsigned char info[10];
        size_t n = sizeof info;
        if ((r = cmd_ack(d, 0xd3, "read block")) || (r = read_block(d, raw, bytes)))
            goto out;
        descramble(raw, rows, (int)ls, s->plane_stride, s->plane_width, s->x_res, d->p.dpi, d->blk_w,
                   blk, side_stride);
        unsigned char cmd43[2] = {0x1b, 0x43};
        if ((r = do_cmd(d, cmd43, 2, NULL, 0, info, &n)))
            goto out;
        hexdump(3, "block info", info, n);
        for (int side = 1; side >= 0; side--)
            if (pages[side] &&
                (r = copy_rows(d, side, blk + side * side_stride, rows, row, pages[side], &last_out[side], &cap[side])))
                goto out;
        rx += bytes;
        row += rows;
        if (!d->page_height && n >= 8) {
            /* the scanner reports how many lines the sheet really has */
            int get = (info[6] << 8) | info[7];
            if (get % s->block_height)
                get += s->block_height - get % s->block_height;
            if (get < d->fullscan_height && (size_t)get * ls < total) {
                ss_log(3, "end of sheet after %d lines", get);
                total = MAX((size_t)get * ls, rx);
            }
        }
    }
    r = SS_OK;
    ss_log(2, "sheet: %d stream lines in %.1fs, front %dx%d%s", row, now_s() - t0, front->width, front->height,
           pages[1] ? "" : " (simplex)");
out:
    free(raw);
    free(blk);
    if (r) {
        ss_page_free(front);
        if (back)
            ss_page_free(back);
    }
    return r;
}

int ss_calibrate_only(ss_device *d)
{
    if (!d->set)
        return SS_ERR_INVAL;
    int r = calibrate_and_arm(d, 0);
    lamp(d, 0);
    d->started = 0;
    return r;
}

/* End of a batch: like Fujitsu's driver, push out whatever is left in the
 * feed path, then switch the lamp off. */
void ss_end(ss_device *d)
{
    if (d->began)
        object_position(d, 0);
    if (d->started || d->began)
        lamp(d, 0);
    d->started = 0;
    d->began = 0;
}

void ss_page_free(ss_page *p)
{
    if (!p)
        return;
    free(p->rgb);
    memset(p, 0, sizeof *p);
}
