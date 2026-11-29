/* scansnap: command-line front end for the ScanSnap S1300 driver */
#include "batch.h"
#include "serve.h"
#include "escl_client.h"
#include "imgproc.h"

#include <errno.h>
#include <getopt.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t g_stop;
static int g_port = 52130; /* where `serve` listens, for when it owns the scanner */
static void on_signal(int sig) { (void)sig; g_stop = 1; }

static const struct {
    const char *name;
    double w_mm, h_mm;
} papers[] = {
    {"letter", 215.9, 279.4}, {"legal", 215.9, 355.6}, {"a4", 210, 297},     {"a5", 148, 210},
    {"a6", 105, 148},         {"b5", 182, 257},        {"card", 85.6, 54.0}, {"receipt", 80, 0},
};

static int mm_to_unit(double mm) { return (int)(mm / 25.4 * 1200 + 0.5); }

static int parse_paper(const char *s, opts_t *o)
{
    if (!strcasecmp(s, "auto")) {
        o->page_w = o->page_h = 0;
        return 0;
    }
    for (size_t i = 0; i < sizeof papers / sizeof papers[0]; i++)
        if (!strcasecmp(s, papers[i].name)) {
            o->page_w = mm_to_unit(papers[i].w_mm);
            o->page_h = mm_to_unit(papers[i].h_mm);
            return 0;
        }
    double w, h;
    if (sscanf(s, "%lfx%lf", &w, &h) == 2 && w > 0 && h >= 0) {
        o->page_w = mm_to_unit(w);
        o->page_h = mm_to_unit(h);
        return 0;
    }
    return -1;
}

static void usage(FILE *f)
{
    fputs(
        "usage: scansnap <command> [options]\n"
        "\n"
        "commands:\n"
        "  status            show scanner model, power source and sensors\n"
        "  scan              scan every sheet in the feeder into one file\n"
        "  serve             background service: Scan button + AirScan for Image Capture,\n"
        "                    Preview and other Macs (what the LaunchAgent runs)\n"
        "  watch             Scan button only; each press scans to --dir\n"
        "  sensors           print sensor changes live (feeder, cover, button)\n"
        "\n"
        "options:\n"
        "  -o, --output FILE      .pdf (multi-page) or .jpg/.png/.tif (one file per page)\n"
        "  -d, --dir DIR          folder for watch mode and default output (~/Documents/Scans)\n"
        "  -r, --dpi N            50..600, default 300 (hardware: 150, 200, 300, 600)\n"
        "  -m, --mode MODE        color | gray | bw   (default color)\n"
        "  -s, --simplex          front side only (default: both sides)\n"
        "  -p, --paper SIZE       auto | letter | legal | a4 | a5 | a6 | b5 | card | WxH (mm)\n"
        "  -P, --photo            photo preset: colour, 600 dpi, front only, photo tone curve,\n"
        "                         no whitening, no blank dropping, no text recognition or\n"
        "                         rotation, JPEG quality 95, one file per photo\n"
        "                         (\"Photo <date>-001.jpg\"). Other options override it\n"
        "      --tone T           document (as scanned, crisp text) | photo (sRGB curve)\n"
        "      --keep-blank       keep blank pages (default: drop them)\n"
        "      --no-crop          keep the full scan area in auto paper mode\n"
        "      --no-deskew        don't straighten sheets that went in at an angle\n"
        "      --no-rotate        don't turn sideways or upside-down pages upright\n"
        "      --no-ocr           PDFs without a searchable text layer\n"
        "      --no-auto-name     name PDFs \"Scan <date>\" instead of after their text\n"
        "      --whiten N         paper whitening 0..30 (default 10, 0 = off)\n"
        "  -q, --quality N        JPEG quality 1..100 (default 80)\n"
        "      --brightness N     -127..127\n"
        "      --contrast N       -127..127\n"
        "      --threshold N      bw threshold 0..255 (default 120)\n"
        "      --exec CMD         after a button scan, run CMD with the saved file as $1\n"
        "      --port N           serve: eSCL port (default 52130)\n"
        "      --local-only       serve: only this Mac can scan (no network sharing)\n"
        "      --no-escl          serve: button scanning only\n"
        "      --firmware FILE    path to 1300_0C26.nal\n"
        "  -v, --verbose          more logging (repeat for protocol traces)\n",
        f);
}

static int open_scanner(ss_device **d, const opts_t *o)
{
    int r = ss_open(d, o->firmware);
    if (r)
        fprintf(stderr, "scansnap: %s\n", ss_strerror(r));
    return r;
}

/* ------------------------------------------------------------------------ */

static int cmd_status(const opts_t *o)
{
    ss_device *d;
    int r = ss_open(&d, o->firmware);
    if (r == SS_ERR_BUSY) {
        char xml[8192], v[64] = "?", adf[64] = "?";
        if (escl_status(g_port, xml, sizeof xml)) {
            fprintf(stderr, "scansnap: %s\n", ss_strerror(r));
            return 1;
        }
        char *p = strstr(xml, "<pwg:State>"), *q = strstr(xml, "<scan:AdfState>");
        if (p) sscanf(p + 11, "%63[^<]", v);
        if (q) sscanf(q + 15, "%63[^<]", adf);
        printf("scanner:   FUJITSU ScanSnap S1300 (held by the scansnap service)\n");
        printf("state:     %s\n", v);
        printf("paper:     %s\n", strstr(adf, "Loaded") ? "loaded" : strstr(adf, "Empty") ? "empty" : adf);
        return 0;
    }
    if (r) {
        fprintf(stderr, "scansnap: %s\n", ss_strerror(r));
        return 1;
    }
    ss_hw_status st;
    printf("scanner:   %s %s\n", ss_vendor(d), ss_model(d));
    printf("power:     %s\n", ss_usb_powered(d) ? "USB bus power (slower)" : "AC adapter");
    if (!ss_get_hw_status(d, &st)) {
        printf("paper:     %s\n", st.paper_in_hopper ? "loaded" : "empty");
        printf("cover:     %s\n", st.cover_open ? "open" : "closed");
        printf("button:    %s\n", st.button ? "pressed" : "up");
        if (st.power_save)
            printf("state:     power saving\n");
    }
    ss_close(d);
    return 0;
}

static int cmd_sensors(const opts_t *o)
{
    ss_device *d;
    if (open_scanner(&d, o))
        return 1;
    printf("watching sensors, Ctrl-C to stop\n");
    ss_hw_status last = {-1, -1, -1, -1, -1}, st;
    while (!g_stop) {
        if (ss_get_hw_status(d, &st)) {
            fprintf(stderr, "lost the scanner\n");
            break;
        }
        if (memcmp(&st, &last, sizeof st)) {
            time_t t = time(NULL);
            char ts[16];
            strftime(ts, sizeof ts, "%H:%M:%S", localtime(&t));
            printf("%s paper=%d top=%d cover=%d button=%d powersave=%d\n", ts, st.paper_in_hopper,
                   st.paper_at_top, st.cover_open, st.button, st.power_save);
            fflush(stdout);
            last = st;
        }
        usleep(100 * 1000);
    }
    ss_close(d);
    return 0;
}

static int cmd_scan(const opts_t *o)
{
    char path[PATH_MAX];
    if (o->output)
        snprintf(path, sizeof path, "%s", expand_home(o->output));
    else
        default_path(o, path, sizeof path);
    ss_device *d;
    int r = ss_open(&d, o->firmware);
    if (r == SS_ERR_BUSY) /* the background service has it: scan through it */
        return escl_scan(g_port, o, path) > 0 ? 0 : 1;
    if (r) {
        fprintf(stderr, "scansnap: %s\n", ss_strerror(r));
        return 1;
    }
    int n = scan_batch(d, o, path, &g_stop);
    ss_close(d);
    return n > 0 ? 0 : 1;
}

static int cmd_watch(const opts_t *o)
{
    fprintf(stderr, "scansnap: watching for the Scan button (Ctrl-C to stop)\n");
    ss_device *d = NULL;
    int was_down = 0, warned = 0;
    while (!g_stop) {
        if (!d) {
            if (!ss_present()) {
                if (!warned)
                    fprintf(stderr, "scansnap: waiting for the scanner (open the feeder cover to power it on)\n");
                warned = 1;
                sleep(2);
                continue;
            }
            int r = ss_open(&d, o->firmware);
            if (r) {
                fprintf(stderr, "scansnap: %s, retrying\n", ss_strerror(r));
                d = NULL;
                sleep(3);
                continue;
            }
            fprintf(stderr, "scansnap: %s %s ready (%s power)\n", ss_vendor(d), ss_model(d),
                    ss_usb_powered(d) ? "USB" : "AC");
            warned = 0;
            was_down = 1; /* ignore a button already held at connect */
        }
        ss_hw_status st;
        if (ss_get_hw_status(d, &st)) {
            fprintf(stderr, "scansnap: scanner went away\n");
            ss_close(d);
            d = NULL;
            continue;
        }
        if (st.button && !was_down) {
            char path[PATH_MAX];
            default_path(o, path, sizeof path);
            fprintf(stderr, "scansnap: button pressed, scanning\n");
            int n = scan_batch(d, o, path, &g_stop);
            if (n > 0 && o->on_done)
                run_hook(o->on_done, path);
            if (n < 0) { /* reset the connection after errors */
                ss_close(d);
                d = NULL;
            }
        }
        was_down = st.button;
        usleep(80 * 1000);
    }
    if (d)
        ss_close(d);
    return 0;
}

int main(int argc, char **argv)
{
    opts_t o = {.dpi = 300, .mode = MODE_COLOR, .duplex = 1, .quality = 80, .threshold = 120,
                .autocrop = 1, .deskew = 1, .ocr = 1, .autorotate = 1, .whiten = 10, .auto_name = 1,
                .dir = "~/Documents/Scans"};
    int verbose = 1;
    enum { O_TONE = 300, O_KEEP = 256, O_BRIGHT, O_CONTRAST, O_THRESH, O_FW, O_EXEC, O_NOCROP, O_WHITEN, O_NOWHITEN,
           O_PORT, O_LOCAL, O_NOESCL, O_GAMMA, O_NODESKEW, O_NOROTATE, O_NOOCR, O_NONAME };
    serve_opts so = {.port = 52130, .escl_gamma = 1.0, .escl_quality = 90};
    static const struct option lo[] = {
        {"output", required_argument, 0, 'o'},     {"dir", required_argument, 0, 'd'},
        {"dpi", required_argument, 0, 'r'},        {"resolution", required_argument, 0, 'r'},
        {"mode", required_argument, 0, 'm'},       {"simplex", no_argument, 0, 's'},
        {"duplex", no_argument, 0, 'D'},           {"paper", required_argument, 0, 'p'},
        {"quality", required_argument, 0, 'q'},    {"keep-blank", no_argument, 0, O_KEEP},
        {"no-crop", no_argument, 0, O_NOCROP},     {"no-deskew", no_argument, 0, O_NODESKEW},
        {"no-rotate", no_argument, 0, O_NOROTATE},  {"no-ocr", no_argument, 0, O_NOOCR},
        {"no-auto-name", no_argument, 0, O_NONAME},     {"whiten", required_argument, 0, O_WHITEN},
        {"no-whiten", no_argument, 0, O_NOWHITEN}, {"port", required_argument, 0, O_PORT},
        {"local-only", no_argument, 0, O_LOCAL},    {"no-escl", no_argument, 0, O_NOESCL},
        {"escl-gamma", required_argument, 0, O_GAMMA},     {"brightness", required_argument, 0, O_BRIGHT},
        {"contrast", required_argument, 0, O_CONTRAST}, {"threshold", required_argument, 0, O_THRESH},
        {"firmware", required_argument, 0, O_FW},  {"exec", required_argument, 0, O_EXEC},
        {"photo", no_argument, 0, 'P'},            {"tone", required_argument, 0, O_TONE},
        {"verbose", no_argument, 0, 'v'},          {"help", no_argument, 0, 'h'},
        {0, 0, 0, 0},
    };
    if (argc < 2 || !strcmp(argv[1], "-h") || !strcmp(argv[1], "--help") || !strcmp(argv[1], "help")) {
        usage(argc < 2 ? stderr : stdout);
        return argc < 2 ? 2 : 0;
    }
    const char *cmd = argv[1];
    int c;
    /* the photo preset goes first so explicit options can override it */
    for (int i = 2; i < argc; i++)
        if (!strcmp(argv[i], "--photo") || !strcmp(argv[i], "-P")) {
            o.photo = 1;
            o.dpi = 600;
            o.mode = MODE_COLOR;
            o.duplex = 0;
            o.keep_blank = 1;
            o.whiten = 0;
            o.tone = TONE_PHOTO;
            o.quality = 95;
            o.ocr = 0;
            o.autorotate = 0;
        }
    optind = 2;
    while ((c = getopt_long(argc, argv, "o:d:r:m:sDp:q:vhP", lo, NULL)) != -1) {
        switch (c) {
        case 'o': o.output = optarg; break;
        case 'd': o.dir = optarg; break;
        case 'r': o.dpi = atoi(optarg); break;
        case 'm':
            if (!strcasecmp(optarg, "color") || !strcasecmp(optarg, "colour")) o.mode = MODE_COLOR;
            else if (!strcasecmp(optarg, "gray") || !strcasecmp(optarg, "grey")) o.mode = MODE_GRAY;
            else if (!strcasecmp(optarg, "bw") || !strcasecmp(optarg, "lineart")) o.mode = MODE_BW;
            else { fprintf(stderr, "scansnap: unknown mode %s\n", optarg); return 2; }
            break;
        case 's': o.duplex = 0; break;
        case 'D': o.duplex = 1; break;
        case 'p':
            if (parse_paper(optarg, &o)) { fprintf(stderr, "scansnap: unknown paper %s\n", optarg); return 2; }
            break;
        case 'q': o.quality = atoi(optarg); break;
        case O_KEEP: o.keep_blank = 1; break;
        case O_NOCROP: o.autocrop = 0; break;
        case O_NODESKEW: o.deskew = 0; break;
        case O_NOROTATE: o.autorotate = 0; break;
        case O_NOOCR: o.ocr = 0; break;
        case O_NONAME: o.auto_name = 0; break;
        case O_WHITEN: o.whiten = atoi(optarg); break;
        case O_NOWHITEN: o.whiten = 0; break;
        case O_PORT: so.port = g_port = atoi(optarg); break;
        case O_LOCAL: so.local_only = 1; break;
        case O_NOESCL: so.no_escl = 1; break;
        case O_GAMMA: so.escl_gamma = atof(optarg); break;
        case O_BRIGHT: o.brightness = atoi(optarg); break;
        case O_CONTRAST: o.contrast = atoi(optarg); break;
        case O_THRESH: o.threshold = atoi(optarg); break;
        case O_FW: o.firmware = optarg; break;
        case O_EXEC: o.on_done = optarg; break;
        case 'P': break; /* handled above */
        case O_TONE:
            if (!strcasecmp(optarg, "photo")) o.tone = TONE_PHOTO;
            else if (!strcasecmp(optarg, "document") || !strcasecmp(optarg, "linear")) o.tone = TONE_DOCUMENT;
            else { fprintf(stderr, "scansnap: unknown tone %s\n", optarg); return 2; }
            break;
        case 'v': verbose++; break;
        case 'h': usage(stdout); return 0;
        default: usage(stderr); return 2;
        }
    }
    if (o.dpi < 50 || o.dpi > 600) {
        fprintf(stderr, "scansnap: dpi must be 50..600\n");
        return 2;
    }
    o.quality = o.quality < 1 ? 1 : o.quality > 100 ? 100 : o.quality;
    if (o.output) /* a file name given on the command line is kept */
        o.auto_name = 0;
    ss_set_log_level(verbose);
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGCHLD, SIG_IGN);

    if (!strcmp(cmd, "status")) return cmd_status(&o);
    if (!strcmp(cmd, "scan")) return cmd_scan(&o);
    if (!strcmp(cmd, "watch")) return cmd_watch(&o);
    if (!strcmp(cmd, "serve")) return serve_main(&o, &so, &g_stop);
    if (!strcmp(cmd, "sensors")) return cmd_sensors(&o);
    if (!strcmp(cmd, "process") && optind + 1 < argc) { /* diagnostics: run the page pipeline on a file */
        ss_page pg = {.dpi = o.dpi};
        if (read_image_rgb(argv[optind], &pg.width, &pg.height, &pg.rgb)) {
            fprintf(stderr, "cannot read %s\n", argv[optind]);
            return 1;
        }
        pg.stride = (size_t)pg.width * 3;
        sink_t sink;
        o.auto_name = 0;
        if (sink_open(&sink, &o, argv[optind + 1]) || sink_add(&sink, &pg, "page")) return 1;
        sink_finish(&sink);
        ss_page_free(&pg);
        return 0;
    }
    if (!strcmp(cmd, "calibrate")) { /* diagnostics, not in usage */
        ss_device *d;
        if (open_scanner(&d, &o)) return 1;
        ss_scan_params p = {.dpi = o.dpi, .duplex = 1};
        int r = ss_begin(d, &p);
        if (!r) r = ss_calibrate_only(d);
        fprintf(stderr, "calibrate: %s\n", ss_strerror(r));
        ss_close(d);
        return r ? 1 : 0;
    }
    fprintf(stderr, "scansnap: unknown command %s\n", cmd);
    usage(stderr);
    return 2;
}
