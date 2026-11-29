/* Shared scanning helpers: options, page sink (PDF or image files), batch scan */
#include "batch.h"
#include "imgproc.h"
#include "namer.h"

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

char *expand_home(const char *p)
{
    static char buf[PATH_MAX];
    if (p[0] == '~' && (p[1] == '/' || !p[1])) {
        snprintf(buf, sizeof buf, "%s%s", getenv("HOME"), p + 1);
        return buf;
    }
    snprintf(buf, sizeof buf, "%s", p);
    return buf;
}

int mkdirs(const char *path)
{
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof tmp, "%s", path);
    for (char *p = tmp + 1; *p; p++)
        if (*p == '/') {
            *p = 0;
            mkdir(tmp, 0755);
            *p = '/';
        }
    return mkdir(tmp, 0755) && errno != EEXIST ? -1 : 0;
}


int sink_open(sink_t *s, const opts_t *o, const char *path)
{
    memset(s, 0, sizeof *s);
    s->o = o;
    const char *dot = strrchr(path, '.');
    if (!dot || strchr(dot, '/')) {
        fprintf(stderr, "scansnap: output needs an extension (.pdf .jpg .png .tif)\n");
        return -1;
    }
    snprintf(s->base, sizeof s->base, "%.*s", (int)(dot - path), path);
    snprintf(s->ext, sizeof s->ext, "%s", dot);
    snprintf(s->path, sizeof s->path, "%s", path);
    if (!strcasecmp(dot, ".pdf")) {
        /* fail now rather than after scanning if the folder isn't writable */
        char probe[PATH_MAX + 16];
        snprintf(probe, sizeof probe, "%s.partial", path);
        FILE *f = fopen(probe, "wb");
        if (!f) {
            fprintf(stderr, "scansnap: cannot create %s: %s\n", path, strerror(errno));
            return -1;
        }
        fclose(f);
        unlink(probe);
        s->pdf = pdfdoc_new(o->ocr);
        if (!s->pdf)
            return -1;
        s->auto_name = o->auto_name && o->ocr;
    }
    return 0;
}

/* Rename to "<folder of s->path>/<name>.pdf" ("<name> 2.pdf", ... if
 * taken) and fill in the PDF's Author, Subject and Keywords */
static void describe_from_text(sink_t *s)
{
    char *text = pdfdoc_text(s->pdf, 3000);
    char name[256], sender[256], kind[256], keywords[256];
    if (!text || doc_describe(text, name, sender, kind, keywords, sizeof name)) {
        free(text);
        return;
    }
    free(text);
    pdfdoc_set_info(s->pdf, sender, kind, keywords);
    const char *slash = strrchr(s->path, '/');
    int dl = slash ? (int)(slash - s->path) : 0;
    char path[PATH_MAX];
    for (int n = 1; n < 1000; n++) {
        if (n == 1)
            snprintf(path, sizeof path, "%.*s%s%s%s", dl, s->path, slash ? "/" : "", name, s->ext);
        else
            snprintf(path, sizeof path, "%.*s%s%s %d%s", dl, s->path, slash ? "/" : "", name, n, s->ext);
        if (access(path, F_OK))
            break;
    }
    snprintf(s->path, sizeof s->path, "%s", path);
    snprintf(s->base, sizeof s->base, "%.*s", (int)(strlen(path) - strlen(s->ext)), path);
}

int sink_finish(sink_t *s)
{
    if (!s->pdf)
        return s->pages;
    int r = s->pages;
    if (s->pages) {
        if (s->o->ocr)
            fprintf(stderr, "scansnap: recognizing text\n");
        if (s->auto_name)
            describe_from_text(s);
        const char *slash = strrchr(s->base, '/');
        if (pdfdoc_write(s->pdf, s->path, slash ? slash + 1 : s->base)) {
            fprintf(stderr, "scansnap: failed writing %s\n", s->path);
            r = -1;
        } else
            printf("%s\n", s->path);
    }
    pdfdoc_free(s->pdf);
    s->pdf = NULL;
    return r;
}

int sink_add(sink_t *s, ss_page *pg, const char *label)
{
    const opts_t *o = s->o;
    proc_opts po = {.mode = o->mode, .tone = o->tone, .autocrop = o->autocrop && !o->page_w && !o->page_h,
                    .deskew = o->deskew, .autorotate = o->autorotate,
                    .whiten = o->whiten, .keep_blank = o->keep_blank, .threshold = o->threshold, .gamma = 1.0};
    double ink = 0;
    image_t im;
    int pr = process_page(pg, &po, &im, &ink);
    if (pr < 0)
        return -1;
    if (pr > 0) {
        fprintf(stderr, "  %s: blank, dropped\n", label);
        s->dropped++;
        return 0;
    }
    int r;
    if (s->pdf) {
        r = pdfdoc_add_page(s->pdf, &im, o->quality);
    } else {
        char path[PATH_MAX];
        snprintf(path, sizeof path, "%s-%03d%s", s->base, s->pages + 1, s->ext);
        r = write_image_file(path, &im, o->quality);
        if (!r)
            printf("%s\n", path);
    }
    image_free(&im);
    if (!r) {
        s->pages++;
        fprintf(stderr, "  %s: %dx%d px (%.2fx%.2f in), ink %.2f%%\n", label, pg->width, pg->height,
                (double)pg->width / pg->dpi, (double)pg->height / pg->dpi, ink * 100);
    }
    return r;
}

/* Scan every sheet in the feeder. Returns pages written, -1 on error. */
int scan_batch(ss_device *d, const opts_t *o, char *path, volatile sig_atomic_t *stop)
{
    /* the photo curve goes into the scanner's tone table, so the software
     * pipeline must not apply it a second time */
    ss_scan_params p = {.dpi = o->dpi, .duplex = o->duplex, .page_width = o->page_w, .page_height = o->page_h,
                        .brightness = o->brightness, .contrast = o->contrast,
                        .tone = o->tone == TONE_PHOTO ? SS_TONE_SRGB : SS_TONE_LINEAR};
    opts_t so = *o;
    so.tone = TONE_DOCUMENT;
    int r = ss_begin(d, &p);
    if (r) {
        fprintf(stderr, "scansnap: %s\n", ss_strerror(r));
        return -1;
    }
    sink_t sink;
    if (sink_open(&sink, &so, path))
        return -1;
    int sheet = 0, err = 0;
    while (!(stop && *stop)) {
        ss_page front, back;
        r = ss_scan_sheet(d, &front, o->duplex ? &back : NULL);
        if (r == SS_ERR_NO_PAPER) {
            if (!sheet)
                fprintf(stderr, "scansnap: the feeder is empty\n");
            break;
        }
        if (r) {
            fprintf(stderr, "scansnap: sheet %d: %s\n", sheet + 1, ss_strerror(r));
            err = 1;
            break;
        }
        sheet++;
        char label[32];
        snprintf(label, sizeof label, "sheet %d front", sheet);
        if (sink_add(&sink, &front, label))
            err = 1;
        if (o->duplex) {
            snprintf(label, sizeof label, "sheet %d back", sheet);
            if (sink_add(&sink, &back, label))
                err = 1;
            ss_page_free(&back);
        }
        ss_page_free(&front);
        if (err)
            break;
    }
    ss_end(d);
    int saved = sink_finish(&sink);
    snprintf(path, PATH_MAX, "%s", sink.path);
    if (saved < 0)
        return -1;
    fprintf(stderr, "scansnap: %d sheet(s), %d page(s) saved%s\n", sheet, sink.pages,
            sink.dropped ? ", blank pages dropped" : "");
    return err ? -1 : sink.pages;
}

void default_path(const opts_t *o, char *out, size_t n)
{
    char dir[PATH_MAX], ts[64];
    snprintf(dir, sizeof dir, "%s", expand_home(o->dir));
    mkdirs(dir);
    time_t t = time(NULL);
    strftime(ts, sizeof ts, o->photo ? "Photo %Y-%m-%d at %H.%M.%S" : "Scan %Y-%m-%d at %H.%M.%S", localtime(&t));
    snprintf(out, n, "%s/%s.%s", dir, ts, o->photo ? "jpg" : "pdf");
}

void run_hook(const char *cmd, const char *file)
{
    pid_t pid = fork();
    if (pid == 0) {
        execl("/bin/sh", "sh", "-c", cmd, "sh", file, (char *)NULL);
        _exit(127);
    }
}

